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

## The trigger, and the trap beside it

The batch needs one `task` call that actually spawns and a later sibling
that fails hard. The tempting composition — a one-shot under
`start_new_session`, the `task` call followed by an untrusted
`run_terminal_command`, leaning on the `/dev/tty` refusal that
`test_piped_one_shot_never_reads_approval_from_stdin` already asserts —
never gets there: `handle_task` gates the spawn behind the same
`run_command_decision` approval whenever the run is not full access, so
with no reachable human the `task` call dies at its own refusal before
any fork, `run_task_cancel` runs over an empty slot table, and the
terminal call never executes. The refusal message is the same string
whichever call hit it, so a test built on that shape can pass its
exit-status and message assertions while pinning nothing new; the gap
surfaces only when the transcript assertions find no `tasks/` directory.
No bypass rescues it: the trust list fills only from an interactive `t`
answer, full access arrives only through the flag, the `/force` toggle,
or an `f` answer, and a full-access run never prompts and gives the
terminal handler no deterministic hard failure at all.

The working trigger answers the approvals instead of failing them: an
interactive run with piped stdin and a two-`task` batch
(`multi_task_response` already builds it), answering `a` at the first
call's approval so that subagent spawns and occupies its slot, then `q`
at the second call's approval — `run_command_decision` maps `q` to a
negative return, so the second `handle_task` fails hard and the round
dies with the first subagent still in flight, which is exactly the state
the branch exists for. (`n` merely refuses and lets the round drain,
the healthy path the existing tests already cover.) The agent exits with
the round-death status 1 and never reaches the drain. The natural home
is the fan-out neighborhood of `test_tools.py`.

## What to pin

- the agent exits with the round-death status instead of hanging on, or
  draining, the orphaned slot;
- the spawned subagent is hard-stopped, not abandoned: the cancel loop
  kills the child's process group and reaps it, so the delegation
  transcript under the session store's `tasks/` directory has stopped
  growing for good — stat it twice around a short sleep and it must not
  move;
- the round's cause stays observable: the second task's approval prompt
  prints before the exit.

The implementer should verify which of these the current cancel path
already guarantees versus what needs fixing — the intent of the branch is
recorded in its comment, but no test holds it to that intent today.

## Mechanics worth remembering

- the slot table is bounded by `MAX_PARALLEL_TASKS`; a full table is
  drained before the next spawn, so a single spawned `task` call always
  holds a real slot and the test needs no slot plumbing;
- the cancel loop shares only its kill ladder with the timeout path:
  both escalate through `terminate_timed_out_child`, but a timeout then
  reports through `finish_task_slot` while the cancel drops the result
  silently — the results die with the round, so neither the transcript
  nor stdout should be expected to carry a task tool reply;
- the delegation transcript is reserved by exclusive create and written
  one flushed line per record, which is what makes "stopped growing" a
  sound assertion, and the reservation happens only for a run with a
  session, so the test needs the session flag before there is a
  transcript to watch;
- the second task's approval must not be answered until the first child
  has logged at least one record — wait for the transcript to become
  non-empty, then send `q` — so the stability assertion watches a live
  writer instead of an empty file, and the double stat then also proves
  the child did not survive the round;
- the spawned subagent races the kill and may issue its own endpoint
  request before it dies, so the scripted endpoint wants a spare
  response for the child: a drained mock prints protocol-error noise
  into the live-streamed task output;
- the harness's `run_agent` asserts a zero exit, so a round-death test
  drives the process the way the piped approval test does — a raw spawn
  with the endpoint and environment wired by hand — rather than through
  the checked helper.
