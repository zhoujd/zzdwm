# Auto-Steer Escalation Cadence

## Problem

The zero-edit ladder in `ai.c` (`add_steer_nudge`, the `nudgeN_round`
and `nudgeN_sent` locals in the turn loop) escalates on round index
alone: gentle at `max_tool_rounds / 8`, firm at `/ 4`, final blame at
`* 3 / 8`, each a one-shot latch checked by exact round equality. A
monitored full-assign run showed the gap this leaves: the gentle nudge
fired at its fraction and the model kept reading for thirteen more
rounds before a human steer produced the first edit — between tiers
nothing reacts to behavior, and a backgrounded one-shot run has no
human to close the gap. The landed-edit counter the ladder already
reads (`dispatch_patches_applied`) knows whether a nudge worked; no
tier escalates on that knowledge.

## Goal

1. Escalate on behavior since the last nudge, not only on round
   index: with zero landed edits since the gentle nudge and several
   more read-only rounds, the firm tier fires early instead of
   waiting for its fixed fraction, and the final tier follows the
   same rule. A turn that lands its first edit keeps silencing every
   remaining checkpoint exactly as today.
2. Optionally make the nudge wording plan-aware: `tasks_render_body`
   already renders the run's task_state plan, and a nudge that cites
   the pending write steps is harder to read as "answer directly if
   the request is read-only" when the task is not read-only. A run
   with no task_state plan keeps the current static wording.

## Requirements

- The thresholds are a design decision: pick the read-only-round
  count and any cap, and pin both paths in `test_agent.py` beside
  the existing `[auto-steer: ...]` ladder assertions — early
  escalation after an ignored gentle nudge, and no escalation once
  an edit lands.
- Every tier keeps its read-only escape open: an investigative task
  is never pressured into fabricating edits.
- Update the ladder description in `doc/steering.md` and the ladder
  comment block in `ai.c` to match the new cadence.
- Delete this brief in the landing commit.
