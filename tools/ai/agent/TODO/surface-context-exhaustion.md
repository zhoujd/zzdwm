# Surface context exhaustion as a distinct exit

Status: open — seeded 2026-12-14 from the split-tests supervised run,
evidence in the run log, design sketched but not pinned to a line-level
plan (the run settles the wording and the exit value).

## Observation

The split-tests supervised one-shot ran 127 rounds, compacted its
context 31 times, squeezed the live window to ~2.7k tokens, and ended
with the model returning nothing: the run printed `(empty response)`
and **exited 0**. Exit-0-with-nothing is the worst failure a
supervisor can see — it is indistinguishable from success without
reading the transcript tail, and it silently strands work that was
mid-flight (that run still had its whole citation-repath phase
unstarted). The run knew it was degraded — the usage summary already
counts the folds (`compacted ×%d`, msg.c:711, bumped by
msg_note_compaction at msg.c:1029) — but the knowledge dies with the
summary line: nothing changes the exit path.

The empty final response is where exhaustion actually surfaces: a
healthy one-shot completion always carries final text
(ai.c:1812-1813), so one-shot + no tool calls + no text + nothing
streamed is the exhaustion signature in miniature.

## Proposal

- In the no-tool-calls end path (ai.c:1807-1817): a one-shot run
  whose final content is empty — and nothing was stream-printed, the
  same guard the branch already uses at ai.c:1809 — prints an
  `error:`-style line naming the fold count (shape: the supervisor
  reading the tail learns "degraded, compacted ×N" without digging)
  and exits a new named status instead of returning 0.
- Exit value: define beside EXIT_TIMEOUT (def.h:73, the 124
  precedent) — 3 is free (0 success, 2 startup error, 124 timeout);
  name it for the condition (EXIT_EMPTY or EXIT_DEGRADED — the run
  picks and documents).
- Interactive mode is unchanged: an empty response re-prompts `[You]`
  and the human sees the state; the `(empty response)` line and the
  session's viability stay a human judgment call there. Only the
  one-shot exit path changes.
- No auto-remedy (no auto `/compact`, no re-ask): a crushed context
  retrying itself burns tokens to reproduce the same crush. The
  distinct exit is the remedy — it hands the supervisor a decision
  point: take over, or resume with a narrower scoped task.

## Residuals, deliberately left

- The threshold question — whether N compactions should warn before
  the empty response arrives — is set aside: the [usage] summary
  already prints the count every one-shot round, and a warning the
  supervisor is not reading adds nothing.
- Subagents share the one-shot shape; a child dying EXIT_EMPTY shows
  up in the task tool result as a non-zero child status, which the
  parent already reports. No special propagation.
- The `(empty response)` print itself stays for interactive mode.

## Tests

- One-shot scripted run whose final scripted response is empty text:
  the error line prints naming the compaction count (0 folds is still
  an empty response — the line says ×0 or omits the count), the exit
  is the new status, and the session transcript survives for
  `--continue`.
- One-shot run with a non-empty final response: exit 0, unchanged.
- Interactive run with an empty response: prints `(empty response)`,
  re-prompts, does not exit.
- A run with folds then a good final response: exit 0 — folds alone
  are not failure; only the empty ending is.

Refer to: harden-receive-timeout.md for the other leg of
supervised-run robustness this pairs with, ai.c:1805-1817 for the
path being gated, and the split-tests run log
(/tmp/split-tests-run.log — `(empty response)` after `compacted
×31`) for the incident.
