# Context Compaction

How the conversation survives pruning and compaction.

Before pruning would delete the oldest message, the agent tries to fold it
into a running summary instead: one buffered, non-streamed summarize request
to the same endpoint, whose reply is pinned as a system message ahead of the
task state so the task thread survives the window. That request rides the
same wait loop as a model round — it announces itself with a `[context]
Folding N message(s)...` line, prints the request markers around itself
(what the TUI turns into its working border), keeps the heartbeat and the
live steering poll alive, and unwinds on ESC or Ctrl+C like any request.
Tool-call pairs still fold and
drop whole. The attempt is rate-limited to roughly once per few rounds, its
tokens join the usage totals, the exit line notes `compacted ×N`, and any
failure falls back to the plain drop-with-a-note — compaction never costs
the session; an ESC spent interrupting a fold never costs it either, since
the fold consumes the gesture instead of leaking it to the idle prompt.
`/compact` folds the older half of the conversation on demand,
and the summary itself is recorded in the session transcript (role
`_summary`) so `--continue` resumes the compacted conversation instead of
the bloat.

A compaction cannot make the model forget what it has already read: every
successful `read_file` and `list_dir`, and every `grep` or `find_files`
sweep, appends one entry to a read ledger
(path and range, or the search root with its pattern or glob), capped at
the newest 48 entries or ~4 KiB, and the
rendered block rides every later request as a pinned system message after
the summary — `[read this session] cli.c (full), msg.c (lines 1-210),
test_agent.py (offset 3000, limit 450). Do not read these again; earlier
reads are folded into the summary.` It is synthesized per request, never
stored in the window, so pruning and folding cannot drop it by
construction; when a fold does fire, one `SYSTEM NOTICE` line joins the
window pointing the model at the ledger instead of the files it just
lost. The entries are recorded in the session transcript (role `_read`)
so `--continue` restores the ledger alongside the summary, and runs that
never touch the file tools carry no block at all. Reads through the
terminal join the same ledger: each `&&`/`;`/`|`-chained segment whose
first word is `sed`, `grep`, `cat`, `head`, or `tail` notes the
workspace files it names, rendered with the segment that read them —
`notes.txt (cmd: grep -n alpha notes.txt)` — so a compaction cannot cost
a command-shaped read either. Command output itself is never recorded;
it is the model's own budget to manage.
