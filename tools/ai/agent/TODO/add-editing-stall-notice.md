# Add An Editing-Stall Notice

Status: done (2026-12-07) — implemented proposal 1, scoped to apply_patch
only: the patches_applied counter (ai.c) counts successful apply_patch
calls, and the soft wrap-up notice appends the zero-edits clause (plus a
`(no patch applied yet)` screen suffix) when it reads zero. Write-shaped
terminal commands do not count — deliberate: they go through human
approval, and a rejected or steered write is not a landed edit. Tests:
test_wrapup_notice_names_a_reading_stall,
test_wrapup_notice_standard_text_once_a_patch_landed.

Goal:

- A reading-only stall gets a nudge that names the stall: when the
  wrap-up notice fires and no file-modifying tool call (apply_patch,
  a write-shaped command) has landed yet, the notice should say so —
  "you have made no edits; if the plan is settled, apply the first
  patch now." Round-count notices alone were read and ignored for
  twenty more rounds in the evidence run; one sentence naming the
  missing edits flipped the model to patching in the next round.

Evidence (supervised --think run, 2026-12-07):

- The wrap-up notice fired at 16 tool rounds ("stop collecting more
  information"); roughly 20 further read-only rounds followed over
  the next ~35 minutes, zero apply_patch calls.
- A single human steering line — "stop reading, start patching now" —
  produced 3 apply_patch calls in the very next round. The model
  responds to the specific instruction, not to the generic budget
  warning.
- Long thinking turns amplify the cost: each read round carried
  45-460 s of hidden reasoning on this endpoint, so ~20 wasted
  rounds were ~25 wasted minutes.

## Proposals

1. The wrap-up notice (ai.c, the "you have already used N tool
   rounds" text) gains a zero-edits clause when the session has no
   apply_patch/write calls so far: state that fact and direct the
   model to apply its first patch. One site, mechanical.
2. Optional earlier variant: the zero-edits clause may fire before
   the full wrap-up threshold (say, half of it), since a session that
   has read for that long without editing is already stalled.

## Tests

- A scripted run of 12 read-only rounds → the notice text includes
  the no-edits clause.
- The same run shape with one early apply_patch → the standard
  wrap-up text, no clause.

## Non-goals

- Judging whether the task needs edits at all — the clause only
  reports the count and suggests the next action; a genuinely
  read-only task (research, review) can ignore it like any notice.
