# Proposal: pin the fan-out cancellation on round death

The task fan-out has no test for its round-death branch. The dispatch loop
(`dispatch_tool_calls` in `dispatch.c`) runs each tool call in a batch in
order and only settles the fan-out after the loop completes
(`run_task_pending` plus `drain_task_slots`); when a handler fails hard —
it returns a negative value, or `wrapup_refuse_call` does — the loop calls
`run_task_cancel` and returns failure so that no spawned subagent outlives
the round that died. The Python suite never exercises that branch: the
parallel-task tests cover concurrency, slot overflow, per-slot deadlines,
bounded output tails, round-limit tolerance, and single-level delegation,
but every call in those runs stays healthy, so `run_task_cancel` runs in
production yet never under test.

## Deterministic trigger

A response whose batch contains a `task` call followed by a
`run_terminal_command` call gives the round both a live subagent and a
failing sibling:

- the terminal command is untrusted (no trusted prefix, no force mode),
  so its handler must consult the human, and the test harness runs the
  agent with `start_new_session`, where opening `/dev/tty` fails — the
  existing approval-collision test already asserts that failure and the
  nonzero exit it produces;
- the `task` call before it spawns a subagent that occupies a slot and
  appends to its delegation transcript under the session store's `tasks/`
  directory.

The batch therefore reaches the failing handler with a subagent
mid-flight, which is exactly the state `run_task_cancel` exists for.

## What to pin

- the agent exits with the round-death status instead of hanging on, or
  draining, the orphaned slot;
- the spawned subagent is hard-stopped, not abandoned: after the round
  dies its transcript stops growing and the child is reaped;
- the terminal call's refusal message still reaches the output before the
  exit, so the cause of the round death stays observable.

The implementer should verify which of these the current cancel path
already guarantees versus what needs fixing — the intent of the branch is
recorded in its comment, but no test holds it to that intent today.

## Mechanics worth remembering

- the slot table is bounded by `MAX_PARALLEL_TASKS`; a full table is
  drained before the next spawn, so a single `task` call always gets a
  slot and the test needs no slot plumbing;
- the cancel loop shares its per-slot cleanup with the timeout path, so a
  test that drives cancellation also guards that shared cleanup;
- the delegation transcript is reserved by exclusive create and written
  one flushed line per record, which is what makes "stopped growing" a
  sound assertion.
