# Add an applied-patches worklog to compaction

Status: done (2026-12-11) — implemented as proposed, with the fold
request itself carrying the worklog text (the sketch's second option)
and one test beyond the sketch: session resume replays the `_patch`
transcript lines into the restored ledger, mirroring `_read`.
Follow-up: a multi-file patch whose joined path list reached the entry
width used to be dropped by the ledger's append guard — precisely the
widest patches, where the pin matters most. It now truncates the joined
list with a trailing "..." there instead, so the stored entry, the
`_patch` transcript line, and the resumed ledger hold one identical
string, and re-apply dedup matches the truncated form.

Goal:

- Mid-run compaction drops the agent's own patch history, and the model
  knows it: observed in the lisp-tools supervised run (2026-12-10),
  the rounds after the fold were spent re-reading lisp.c, toolcall.c,
  and ai.c — files it had itself just written — to re-sync what was
  already there before the next patch could land. At 4–6 minutes per
  round on a slow endpoint, the re-orientation is the most expensive
  part of a long delegated run.
- The pinned-reads head already solves this class for inputs: the read
  ledger is "recorded by the dispatcher, so a compacted model re-reads
  its plan, not its inputs. Compaction cannot touch it by construction:
  the block is synthesized per request and never stored in messages[]"
  (msg.c:50-61). Nothing pins self-authored changes — the summarize
  prompt asks the model to keep "files touched" (msg.c:42-45), but
  that rides summary discipline, not machinery.

Proposal:

- A second ledger beside the read ledger, same shape: tool_apply_patch
  (tool.c:653) records one entry per successfully applied patch —
  the file path, the hunk count, and a one-line summary of the first
  hunk's change (the first line pair of its SEARCH block, truncated
  the way ledger command entries truncate, MAX_LEDGER_CMD-style).
- The block synthesizes per request beside the read ledger's, capped
  the same way (MAX_LEDGER 48 / MAX_LEDGER_BYTES 4096, msg.c:55-56),
  oldest entries dropping. Pinned text in the house voice:

  "Patches you applied this session: lisp.c (4 hunks, first: host_run
  gains the in_tool_handler gate), ... Do not re-read these files to
  learn your own changes; the last state you saw is already your own."

- Entries are pointers, not diffs: the patch content itself stays in
  the messages until compaction folds it, and after the fold the worklog
  is enough to keep the model from re-deriving it — the same bargain
  the read ledger makes.

Implementation sketch:

- PatchEntry array and bookkeeping in msg.c beside read_ledger
  (msg.c:71); the record call at the apply success path (tool.c:653);
  the block emission wherever the read ledger's block is emitted.
- msg_note_compaction (msg.c:794) — or the fold request itself — gains
  the worklog text so the summarizer's context agrees with the pin.
- Tests in test_agent.py: a scripted session with two apply_patch
  rounds and a compaction; the follow-up request carries the worklog
  block naming both files; a cap test drives 50 patches and asserts
  the oldest drops; without a session the block never appears.
