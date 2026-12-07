# Lead The Patch Guidance With A Worked Example

Status: done (2026-12-07) — implemented proposal 1: the apply_patch tool
description now leads with a worked example (notes.txt, one
SEARCH/REPLACE hunk) before the prose rules; the rejection message is
unchanged. Test: test_patch_guidance_leads_with_a_worked_example;
envelope-rejection tests untouched and green.

Goal:

- The model's first apply_patch send should already be in
  SEARCH/REPLACE form. Today the guidance describes the format in
  prose, the model's training prior (the Codex `*** Begin Patch`
  envelope) wins the first send, and the shipped one-round rejection
  teaches the format only after a full round — plus the long thinking
  turn the conversion costs. A minimal worked example placed before
  the prose gives the prior something concrete to imitate.

Evidence (supervised --think run, 2026-12-07):

- The first patching round sent 3 apply_patch calls, all in the
  Codex envelope. reject-codex-patch-envelope.md's design goal —
  rejected in one round, error specific enough to fix in exactly one
  round — was met: the next round carried 6 SEARCH/REPLACE patches.
- But that next round was one of the run's longest thinking turns
  (~4.5 minutes of hidden reasoning) re-composing hunks the model
  had already written once. The format race is lost before the first
  send; the rejection recovers, it does not prevent.

## Proposals

1. The apply_patch tool guidance leads with a worked example —
   a path line, one SEARCH/REPLACE block of two or three lines —
   before the prose rules. The model imitates examples far more
   reliably than it follows prose; the read-ledger run showed the
   same shape (the pinned spec with concrete text beat prose
   recollection).
2. The rejection message keeps its current text unchanged — it
   already carries the full form; no need to duplicate the example
   there.

## Tests

- The advertised apply_patch guidance contains a worked block (a
  `<<<<<<< SEARCH` / `=======` / `>>>>>>> REPLACE` triple).
- Existing envelope-rejection tests stay green — guidance change
  only, no parser behavior touched.

## Non-goals

- Accepting or translating the Codex envelope — it stays rejected,
  never executed; see reject-codex-patch-envelope.md. This TODO
  changes only what the model sees before its first send.
