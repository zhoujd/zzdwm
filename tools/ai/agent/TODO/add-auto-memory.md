# Add Auto Memory

Status: done — 2026-12-12. Landed in full: memory.c/memory.h
(load/save/delete/index over ~/.ai/projects/<slug>/memory/, mkdir -p
semantics on store create), Makefile wiring, a `memory` tool
(save/delete/list), a read_file memory exemption, a `/memory`
command, and a system-prompt guardrail against printing the store's
absolute path. memory_load runs at the top of conversation_reset
(post-chdir, so entries are workspace-keyed under `-C`) and is
idempotent via a load-once guard, so `/new` keeps in-memory entries
while memory_save persists them durably. Verified end-to-end: 9/9
memory tests, full `make test` green (361/361 + 36/36). Memory tests
run with cwd=workspace so the session slug matches the workspace.

## Goal

A per-workspace memory the agent keeps across sessions, stored under the
`~/.ai/projects/<slug>/` directory the session store already owns — the
convention Claude Code itself uses (`~/.claude/projects/<slug>/memory/`).
Compaction loses detail within a session and `/new` ends a conversation;
memory is the durable layer on top: facts that should outlive both — how
this repo is built and tested, which flakes are known, what the user
prefers. Zero new dependencies: plain C, the skills frontmatter parser's
shape, the `task_state` tool's plumbing.

```
 ~/.ai/projects/<slug>/memory/
 ├── MEMORY.md     one line per memory: - [name](name.md) — description
 └── <name>.md     ---\n description: one line\n ---\n body …

 conversation start                       memory tool (model-driven,
 ┌────────────────────────────┐           no command approval)
 │ system message:            │           ┌───────────────────────────────┐
 │  MEMORY.md listing (4 KiB  │   model   │ {"action": "save"|"delete",   │
 │  cap) + read-on-demand rule│ ◄───────► │  "name": "...", "content": …} │
 └────────────────────────────┘           └───────────────────────────────┘
        ▲  read_file (scope-exempt,          │ writes <name>.md and rewrites
        │  read-only, exact directory)       │ MEMORY.md atomically; prints
        └───────────────────────────────────┘ [memory] saved <name>
```

Requirements:

- Store: `session_store()` (session.c) already builds
  `~/.ai/projects/<slug>`; memory lives at `<store>/memory`. The Landlock
  rules already grant `~/.ai` access for session transcripts, so memory
  rides the same exemption. No `HOME`, or an unwritable store: silent
  no-op, as with a missing skills directory.
- Format: one fact per file `<name>.md` — frontmatter `description:` only
  (the filename is the name; the skills name/description parsing shape, no
  new parser), then the markdown body. `MEMORY.md` holds one line per
  memory: `- [name](name.md) — description`, rewritten whole on every
  save and delete.
- Read: at conversation reset — the `add_skills_message` slot in ai.c, a
  system message that survives context pruning and `/new` — inject the
  `MEMORY.md` listing, capped at 4 KiB with an elision count line when
  longer, plus the instruction to read
  `~/.ai/projects/<slug>/memory/<name>.md` with `read_file` when a task
  matches. `read_file`'s scope validation gains a read-only,
  exact-directory exemption for the memory directory so the model pulls
  bodies through its normal tool; arbitrary paths outside the workspace
  stay rejected.
- Write: a `memory` tool in the `task_state` shape — `action: save` or
  `delete`, `name`, `content`. Saves write the file and rewrite the index
  rename-atomically (the `add-atomic-patched-file-saves` pattern); saving
  an existing name overwrites it and refreshes its index line. No command
  approval gate — this is local metadata, not a shell command — but every
  save and delete prints `[memory] saved <name>` / `[memory] deleted
  <name>`, routed to the thoughts pane (the `[skill]` precedent), so
  pollution is visible and the delete verb is the remedy.
- Caps: name kebab-case, ≤ 64 bytes; description ≤ 512 bytes (the skill
  budget); content ≤ 8 KiB; ≤ 128 files. The guards live in the tool, not
  the prompt: oversized or malformed names and content fail as tool
  errors the model can see and retry.
- System prompt: one guardrail sentence — memories carry durable facts
  only, never credentials, API keys, or verbatim command output.
- Human surface: `/memory` lists `name: description` (the `/skills`
  precedent, read-only). No write path through slash commands; that
  alternative was rejected in favor of the model-driven tool.
- One-shot runs and `-S` resume inject the index at start alike: memory is
  workspace state, not conversation history.

Tests: a fake `HOME` under a temp directory — a `memory` save writes both
files and echoes the marker; the next conversation start carries the
index as a system message; `read_file` reads a memory body from outside
the workspace and still rejects an arbitrary outside path; delete removes
the file and its index line; the caps reject an oversized name and an
oversized body; the injected index survives `/new` and compaction.

Refer to: `TODO/enable-skill.md` for the catalog-injection pattern this
mirrors, `TODO/add-task-state.md` for the local-state tool plumbing, and
`session_store()` in session.c for the store path.
