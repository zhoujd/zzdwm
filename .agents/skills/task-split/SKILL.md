---
name: task-split
description: Break multi-step tasks into a checklist tracked with the plan tool (or an inline fallback) before executing. Use when a task needs three or more steps, touches multiple files, or will span many command rounds.
---

# Task Split

Work from a checklist held in the plan tool so long tasks stay on track
and reviewable by the human.

1. Before executing anything multi-step, call the `plan` tool with the
   full checklist:

   ```text
   goal: <one line>
   1. [ ] step one
   2. [ ] step two
   3. [ ] step three
   ```

   Send the complete checklist every time, never a delta. The human sees
   each update as `[Plan updated]:`.

2. Execute one step at a time: one command per tool call, then re-send
   the plan with the finished step ticked `[x]`. Only mark `[x]` after
   command output confirms the step; never pre-mark.

3. The pinned plan reappears in every later request even when the
   conversation drops old turns, so there is no need to re-read it.

4. If a step proves wrong, rewrite the plan with corrected steps instead
   of drifting silently.

5. Finish with the final all-`[x]` checklist, a one-line outcome per
   step, then clear the plan by sending an empty checklist.

## When no plan tool is available

Some sessions have no `plan` tool (check the tool list; a ToolSearch for
"plan" that returns nothing relevant is a strong signal). Do not skip
the skill in that case — fall back to an inline checklist in the
conversation:

- Before the first step, print the same `goal:` + numbered `[ ]`
  checklist as a markdown list in the reply, prefixed with a bold
  `**goal:**` line.
- After each step's command output confirms it, re-send the full
  checklist (never a delta) with the finished step ticked `[x]`, then
  continue with the next step in the same reply.
- Apply the same rules as above: one verifiable step per tick, rewrite
  instead of drifting, and close with the all-`[x]` checklist plus a
  one-line outcome per step.
- Because the inline plan is not pinned by the harness, re-send it from
  memory if a later request drops earlier turns; do not ask the user to
  restore it.

Keep steps small enough that each is a single verifiable command or
edit. When a step needs sub-steps, split it while rewriting the plan.
