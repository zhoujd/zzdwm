# Add Subagent Transcripts [DONE]

Status: done (2026-12-12) — implemented as proposed in commit 5651ab1.
  With a session active, every `task` child appends its own transcript
  under `.ai/tasks/<stem>.t<n>.jsonl` (n = next unused index at spawn,
  capped at 1024), the tool result carries a `Transcript: <path>`
  pointer line, and `--continue` never picks a child file. Without a
  session nothing changes and `.ai/` is not created. Both open
  questions settled as proposed: no automatic pruning, and external
  `--resume` parents key transcripts to the workspace cwd. Verified
  by the full suite plus four new tests: first delegation writes t0,
  second writes t1, no session writes nothing, `--continue` resumes
  the parent.

Goal:

- Phase 1 of add-subagents.md disabled child transcripts on purpose:
  "the tool result in the parent's session.jsonl is the record; two
  writers appending to the same `.ai/session.jsonl` is a corruption
  risk for no benefit yet." Named sessions removed that reason — a
  child can own a distinct file — and the shortcut's cost shows on
  real delegations: a subagent's reasoning survives only as a
  tail-truncated stdout tail in the parent's transcript.
- When a session is active (`-S`, `--continue`, `--resume`), every
  `task` child appends its own transcript under `.ai/tasks/` so
  delegated work is auditable after the fact. Without a session
  nothing changes — the tool result remains the record, and `.ai/` is
  still never created.

Implementation sketch:

- No new session machinery. The child is already a re-exec of this
  binary, so `run_task` extends the child argv with
  `--resume .ai/tasks/<stem>.t<n>.jsonl` — the external-path route
  through `parse_resume_flag`/`session_target_set`, which carries no
  name restrictions, and append mode simply creates a fresh file.
  `session_write_line`'s per-line `fflush`/`fdatasync` and
  `session_open`'s torn-line separator come along for free. The
  parent creates `.ai/tasks` itself, since `session_open` only ever
  mkdirs `.ai`.
- `<stem>` is the active session's name (or the `--resume` file's
  basename); `<n>` is the next unused index for that stem, found by
  scanning the directory at spawn time — deterministic, and it makes
  this feature compose with add-parallel-tasks.md, whose spawns all
  happen before any fork.
- The depth guard is untouched: `AI_SUBAGENT=1` still removes the
  `task` tool from the child. Where startup turns that env var into
  the blanket no-write guard (`session_subagent` in session.c:100), an
  explicitly requested `--resume` target wins — the guard exists to
  stop two writers on one file, and an assigned distinct path is
  exactly the opt-out.
- `find_newest_session` scans only top-level `*.jsonl` entries of
  `.ai` (`S_ISREG` skips the subdirectory), so a child transcript can
  never become the next `--continue` target.
- The tool result gains one pointer line before the output tail
  (`Transcript: .ai/tasks/<stem>.t<n>.jsonl`) so the association
  survives in the parent's transcript even if the file is later
  pruned.
- Roughly 50 lines in run.c plus the one-line guard change. Tests:
  with `-S work` a `task` call produces `.ai/tasks/work.t0.jsonl`
  while the parent transcript still holds the tool result; a second
  delegation writes `t1`; without a session no file appears;
  `--continue` after the run picks the parent session, never the
  child file.

Open questions:

- Retention: transcripts accumulate one file per delegation. Proposed
  no automatic pruning — it composes with add-session-listing.md's
  `--prune` (or plain `rm`), and silently deleting an audit trail is
  the worse failure mode.
- External `--resume` parents still write into workspace-relative
  `.ai/tasks/`? Proposed yes — the directory is keyed to the
  workspace, not to the parent file's location, and the pointer line
  keeps the two findable.
