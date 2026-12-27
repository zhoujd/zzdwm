# One job tool with an action

Status: open

## Problem

Three sibling tools — start_job, job_status, stop_job — each carry a
slice of one lifecycle, and the seams show: every description
cross-references its siblings ("poll with job_status", "Job id
returned by start_job"), the result strings re-teach the family one
message at a time ("job_status without id lists them", "stop it with
stop_job %d"), and the tools array — sent with every request except
the wrap-up final — pays three descriptions for one noun. The memory
tool already settled the better shape in this schema: one tool, an
action parameter, per-action fields. A job tool with action
start/status/stop (and list) does the same for background jobs.

## Goal

One `job` tool, one description carrying the whole lifecycle, an
action enum the model can see in the schema instead of discovering
through error strings:

- start: one long-running command as a background job, returning
  job:N started — exempt from the command timeout, stdin at EOF,
  output appending to the job log.
- status: with an id, the state (running, paused, exited, stopped),
  elapsed time, and the bounded log tail.
- stop: the SIGCONT-then-SIGTERM-then-SIGKILL ladder on one job.
- list: the one-line-per-job summary.

## Requirements

- The jobs engine (jobs.c) is untouched: this is the tool-call
  surface only — the tool.h enum, toolcall.c classification, parse,
  and argument echo, the dispatch handlers, the request.c schema
  entry, the prompt.c line naming the three tools, the lisp.c tool
  name list, the read-only analyst set's error message that names
  them, and the result strings' sibling-teaching.
- Per-action argument validation, malformed-argument errors visible
  the way the other tools' checks behave: an unknown action, start
  without a command, stop without an id.
- Per-action approval and timeout semantics are invariants the merge
  must not blur: status is read-only without approval; start is
  exempt from the command timeout under the same approval and
  workspace rules as a foreground command; stop is gated like
  running a command.
- Design fork, decide and document: a list action with status
  requiring an id, or status-without-id keeps listing (today's
  taught habit) with list as an explicit spelling of the same reply.
- The old three names leave the schema outright: the agent's own
  tools array is the contract and nothing external calls them. Old
  session transcripts still replay — history messages are strings,
  and only new calls classify through the merged name.
- doc/jobs.md and the prompt line learn the single tool.

## Tests

- test_jobs.py rewritten to the merged call shape, pinning each
  action's reply, the per-action malformed-argument errors, and the
  approval/timeout invariants per action.
- The handful of call sites in test_tools.py, test_agent.py, and
  test_tui.py updated; the e2e suite (test_ai.py) checked for stale
  names.
