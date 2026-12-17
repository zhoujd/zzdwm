# Add Parallel Task Fan-Out

Status: done (2026-12-12) — implemented as proposed. The task calls of
  one response run concurrently in up to `MAX_PARALLEL_TASKS` = 4
  slots; a full table is drained before the next spawn, so further
  calls queue rather than fail. Results hand off in spawn order and
  attach to their own calls, each slot keeps its own deadline, and the
  system prompt now suggests several independent task calls per
  response. Verified by the full suite plus three new fake-endpoint
  tests: overlap, more calls than slots, per-slot deadline.

Goal:

- Several `task` calls in one model response run concurrently instead
  of back to back. One response already carries multiple calls —
  `add_assistant_response` stores them together and
  `dispatch_tool_calls` walks them in order — but each `handle_task`
  blocks inside `run_task` until its child exits, so three delegations
  cost three sequential waits.
- Bounded blast radius: a small fixed-width table shaped like the jobs
  one, the same depth-1 guard (`AI_SUBAGENT=1` leaves the child with
  no `task` tool), the same approval story as the sequential path.

Implementation sketch:

- Split `run_task` (run.c) at its wait loop: `run_task_spawn` keeps
  the fork, the env (`AI_SUBAGENT=1`), the pipes and `setpgid`;
  `run_task_wait` keeps the streaming capture, the timeout and the
  status reporting. The sequential call site in `handle_task` becomes
  spawn + wait with byte-identical behavior.
- A `Task tasks[MAX_PARALLEL_TASKS]` table (capacity 4 proposed) in
  run.c, managed like `Job jobs[MAX_JOBS]` (jobs.h): slot scan, pid,
  deadline, capture buffer. `handle_task` spawns into a free slot;
  when `dispatch_tool_calls` has walked every call in the response, it
  drains the table before the round loop builds the next request.
- Results are appended in call position, not finish order, so history
  stays deterministic; a fast child never blocks a slow one's report,
  and each child runs against the parent's `command_timeout` as its
  own deadline.
- Overload policy: `MAX_TOOL_CALLS` bounds one response, the table
  bounds concurrency. Calls beyond the table wait for the drain and
  then spawn — serialized, never refused.
- Approvals unchanged: terminal-mode children read their own approvals
  from /dev/tty (prompts from several children interleave; accepted
  cost). Under the TUI the child still drops to `--no-shell` unless
  full access, so fan-out adds no TUI plumbing.
- Roughly 120 lines in run.c plus the drain loop. Tests against the
  fake endpoint: two `task` calls in one response both execute and
  produce two results in call order; a response with more task calls
  than slots still completes; a child that outlives its deadline
  reports the same timeout line as the sequential path; the existing
  delegation tests stay green.

Open questions:

- Drain point: end of `dispatch_tool_calls` (proposed) or lazily at the
  next request? Effectively the same instant; proposed as stated so
  no tool result can be lost between phases.
- Should `job_status` see running tasks too? Not bundled — jobs stay
  shells, tasks stay re-execs; two tables, two verbs.

## Evidence (2026-12-05)

- Endpoint concurrency, measured with minimal one-shot smoke tests: a
  solo trivial request takes ~2.7 s (1.8k tokens in, one round); two
  launched simultaneously finish in ~2.1 s and ~1.8 s each. The
  gateway overlaps concurrent requests rather than queueing them, so
  overlapping children genuinely overlaps wall time.
- Round latency scales with context and generation size, not fixed
  cost: the supervised add-markdown-export.md run averaged ~100 s a
  round over ~7k-token parent contexts, while an empty-context child
  starts at 1.8k. Delegation moves rounds onto the cheap end of both
  axes at once — and fan-out removes the back-to-back child waits that
  currently make that trade unattractive.
- The same run used zero `task` calls: the table only pays where the
  model chooses to delegate. Its recon phase (47 reads across ~40
  minutes) is exactly the shape fan-out compresses; the build-fail-fix
  repair loop is serial by nature and unaffected (that cost belongs to
  add-loop-guardrails.md). Adoption therefore needs a system-prompt
  sentence suggesting several independent `task` calls in one response
  for read-heavy fan-out — without it the slots stay empty.
