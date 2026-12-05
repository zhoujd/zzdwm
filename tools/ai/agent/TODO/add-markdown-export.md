# Add Markdown Conversation Export

Status: done (2026-12-05); C implementation, tests, and documentation
complete. `/export [file]` walks the in-memory `messages[]` from
msg.c, so ephemeral no-`-S` runs export too: `## User` / `## Assistant`
sections, and assistant tool turns render one fenced block per call
with the matching tool result inside the same fence. The default
target is the session stem plus `.md` under `.ai/`, a `.md` beside an
external `--resume` file, or `conversation.md` in the working
directory; an explicit argument is used verbatim and an existing file
is overwritten. An empty conversation writes no file and prints
`[export] nothing to export yet`; success prints `[export] wrote N
messages to <path>`. Open questions resolved: plan and compaction
summary sections are not included (the JSONL transcript keeps them for
`--continue`), and existing files are overwritten silently as
proposed. Five export tests in `test/test_agent.py` cover the scripted
conversation, the empty-conversation and post-`/new` cases, and the
`/help` listing.

Goal:

- `/export [file]` writes the live conversation as readable Markdown:
  user turns as `## User` sections, assistant text as `## Assistant`,
  each tool call and its result as fenced blocks. Transcripts are
  JSONL for machines (`--continue` replays them); nothing today turns
  one into something a human reads, shares, or files in a ticket.
- Works for ephemeral runs too: the export walks the in-memory
  `messages[]` from msg.c, not the transcript, so a default no-`-S`
  conversation can still be exported.

Implementation sketch:

- A new handler in ai.c beside the other slash commands (`/export`
  joins `/new`, `/compact`, `/force` in `/help`). For each
  `messages[i]` with a non-system role: parse the stored JSON with the
  embedded cJSON — the same strings `session_rewrite_compacted`
  already walks — and pull the role and content fields.
- Rendering: `ROLE_USER` → `## User` + text; `ROLE_ASSISTANT` →
  `## Assistant` + text; `ROLE_ASSISTANT_TOOLS` → assistant text plus
  one fenced block per stored tool call (the arguments
  `add_assistant_response` re-serializes via
  `append_tool_call_arguments`); `ROLE_TOOL` → the result inside the
  previous call's fence. No truncation or re-escaping is needed:
  every message is MESSAGE_SIZE-bounded and already JSON-escaped, and
  the export writes the decoded text.
- Default path: the session's stem with a `.md` suffix when the
  session lives under `.ai/`; a `.md` beside an external `--resume`
  file; `conversation.md` in the working directory otherwise. An
  explicit argument is used verbatim. Success prints
  `[export] wrote N messages to <path>`; an empty conversation writes
  nothing and says so.
- One-shot mode is untouched: export is an interactive slash command;
  a future `--export` CLI flag can reuse the same writer but is not
  bundled.
- Roughly 130 lines in ai.c. Tests: a scripted conversation against
  the fake endpoint covering user, assistant-with-tools, and tool
  messages, then `/export` to a temp path and assert the section
  headers and one fenced block per call; `/new` then `/export` writes
  a one-message file; export with no conversation creates no file.

Open questions:

- Include the active plan and compaction summary? Proposed yes, as
  final `## Plan` / `## Summary` sections rendered from the same state
  `session_log_plan`/`session_log_summary` serialize — they are part
  of what the next session would resume.
- Overwrite an existing file? Proposed: overwrite silently, same as
  the transcript itself; the explicit-argument form makes the intent
  clear enough.
