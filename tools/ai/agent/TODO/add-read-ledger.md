# Pin A Read Ledger Against Context Compaction

Status: proposed (2026-12-05) — evidence from the supervised run on
add-session-listing.md: the first launch spent 105 minutes re-reading
the repository after every compaction and never wrote a line of code;
pinning the spec with `-f` fixed the second launch, which read
surgically and stayed on-script — but `-f` is launcher discipline,
not agent capability.

Goal:

- After a compaction the model keeps what it has already read, as a
  mechanical fact it cannot forget and does not have to maintain:
  a read ledger pinned into every request, so a compacted model
  re-reads its plan, not its inputs. The failure below is not the
  model being careless — every pinned channel the agent has today
  (summary, plan, task state) requires the model to choose to use it.

Evidence (session-listing run, 2026-12-05):

- First launch: 57 rounds, 12 compactions (roughly one per five
  rounds), 612k in / 597k out tokens, 21 exploration commands, zero
  apply_patch calls in 105 minutes. Each compaction dropped the
  accumulated understanding; the model re-listed directories and
  re-read files it had already read (`add-command-timeout.md` read
  twice, `tui.c` echoed twice) with enormous hidden reasoning between
  compactions, converging on nothing. Killed at 57 of the default 128
  rounds.
- Second launch, same TODO, one change: the spec attached with
  `-f TODO/add-session-listing.md` plus a directive prompt naming the
  files to read once. The model went straight to targeted reads
  (`sed -n` slices, `grep -rn find_newest_session`) — the spec was
  still there after every compaction, so exploration never restarted.
- The agent already has three compaction-proof channels —
  `msg_append_context` (msg.c:484) pins the folded summary, the plan,
  and the task state ahead of the window's messages — but all three
  are opt-in for the model. Nothing mechanical records what the model
  has already seen. (`-f` attachments are launcher-side and capped at
  8.)

## Proposals

1. A read ledger in msg.c beside `current_plan` and
   `context_summary`: the dispatcher appends one entry per successful
   read_file and list_dir (path plus range), capped (last 48 entries
   or ~4 KiB, evicting oldest — cheap to pin, and a session that
   reads more than that has bigger problems). Rendered in
   `msg_append_context` as a system block after the summary and
   before the plan:
   `[read this session] session.c (lines 1-210), cli.c (full),
   test_agent.py (offset 3000, limit 450). Do not read these again;
   earlier reads are folded into the summary.`
   Compaction cannot touch it by construction — it is synthesized per
   request, never stored in `messages[]`.
2. A one-line directive appended to the compaction note
   (`msg_note_compaction`): when a compaction fires, tell the model
   explicitly — the ledger above is authoritative, re-read the plan,
   not the files.
3. Optional prompt sentence in the tool guidance advertising the
   ledger: "for multi-file changes, record your plan in the plan
   tool; the read ledger remembers what you have already read." Cheap
   but non-mechanical; the ledger works even if the model ignores it.

## Tests

- Two scripted reads → the next request's messages contain the
  ledger system block naming both paths.
- Force `/compact` (or fill the window to trigger the automatic
  pass) → the ledger block is still present in the following request.
- Cap: 60 scripted reads → only the newest 48 entries ride.
- No reads → no ledger block (zero overhead for chat-shaped runs).

## Non-goals

- Summarizing file contents into the ledger — the folded summary
  already carries what mattered; the ledger states only that a read
  happened and where.
- Changing compaction cadence or MAX_MESSAGES — the ledger reduces
  the cost of a compaction, not its frequency.
- Tracking terminal-command reads (`cat`/`sed` in a command): the
  ledger covers the file tools, where the tool layer sees the access
  directly; command output is the model's own budget to manage.
