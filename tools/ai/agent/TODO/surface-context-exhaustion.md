# Surface context exhaustion as a distinct exit

Status: done (2026-12-15) — EXIT_EMPTY_RESPONSE (3) landed as sketched,
with the exit paths pinned in test_agent.py.

## Observation

The split-tests supervised one-shot ran 127 rounds, compacted its
context 31 times, squeezed the live window to ~2.7k tokens, and ended
with the model returning nothing: the run printed `(empty response)`
and **exited 0**. Exit-0-with-nothing is the worst failure a
supervisor can see — it is indistinguishable from success without
reading the transcript tail, and it silently strands work that was
mid-flight (that run still had its whole citation-repath phase
unstarted). The run knew it was degraded — the usage summary already
counts the folds (`compacted ×%d`, msg.c:711, bumped inside
msg_compact) — but the knowledge dies with the summary line: nothing
changes the exit path.

The empty final response is where exhaustion actually surfaces: a
healthy one-shot completion always carries final text, so one-shot +
no tool calls + no text + nothing streamed is the exhaustion
signature in miniature.

## Proposal (as landed)

- In the no-tool-calls end path (ai.c:1837-1853): a one-shot run whose
  final content is empty — and nothing was stream-printed, the same
  guard the branch already uses — prints
  `error: empty final response, compacted ×%d: the context is likely
  exhausted; the session survives, so resume with --continue and a
  narrower task, or take over.` and returns -agent_exit_status after
  setting it, the exact idiom the tool-call leg below it uses. The
  count always prints, ×0 included: zero folds tells the supervisor
  compaction was not the story, which is its own diagnosis.
- Exit value: EXIT_EMPTY_RESPONSE, 3 (def.h:73-78) — 0 success, 1
  generic failure, 2 startup error, 124 timeout, 130 cancelled, so 3
  names this condition without colliding. The status is only claimed
  when the run was still succeeding (`agent_exit_status ==
  EXIT_SUCCESS` at ai.c:1850): an interrupted or timed-out run keeps
  the status it already earned.
- The count rides a new accessor, msg_compaction_count (msg.c:1035,
  msg.h:78), reading the counter the [usage] summary already prints.
- Interactive mode is unchanged (ai.c:1854-1855): an empty response
  re-prompts `[You]` and prints `(empty response)`; the session's
  viability stays a human judgment call there. Only the one-shot exit
  path changes.
- No auto-remedy (no auto /compact, no re-ask): a crushed context
  retrying itself burns tokens to reproduce the same crush. The
  distinct exit is the remedy — it hands the supervisor a decision
  point: take over, or resume with a narrower scoped task.

## Residuals, deliberately left

- The threshold question — whether N compactions should warn before
  the empty response arrives — is set aside: the [usage] summary
  already prints the count every one-shot round, and a warning the
  supervisor is not reading adds nothing.
- Subagents share the one-shot shape; a child dying 3 shows up in the
  task tool result as `exit status 3`, which the parent already
  reports. No special propagation.
- The `(empty response)` print itself stays for interactive mode.

## Tests (as landed)

- test_agent.py test_one_shot_empty_final_response_exits_distinctly:
  Popen one-shot whose single scripted response is empty text — the
  error line prints naming ×0, exit 3, and the session survives: a
  `--continue` leg resumes it and the conversation goes on.
- test_agent.py test_one_shot_empty_final_response_after_tool_round:
  the round-loop return site (empty after tool work, not only on the
  first response) carries the same 3.
- test_agent.py test_one_shot_nonempty_final_response_exits_zero:
  tool round then real text — exit 0, no error line.
- test_agent.py test_interactive_empty_response_stays_interactive:
  `(empty response)` prints, the prompt returns, one request, no exit.
- test_agent.py test_folds_then_a_good_final_response_exit_zero:
  the MAX_MESSAGES fold shape (`, compacted ×1`) ending in real text
  — exit 0; folds alone are not failure.

Refer to: harden-receive-timeout.md for the other leg of
supervised-run robustness this pairs with, ai.c:1837-1853 for the
path being gated, and the split-tests run log
(/tmp/split-tests-run.log — `(empty response)` after `compacted
×31`) for the incident.
