# Reject The Codex Patch Envelope By Name

Status: done (2026-12-05) — shipped with one deliberate deviation
from the proposal's placement: detection runs in `handle_apply_patch`
through a grammar-aware scan (`tool_patch_codex_markers` in tool.c)
before the path preflight, not inside the `tool_apply_patch` parser —
the preflight would otherwise mask the envelope as an unresolvable
path, which is the exact confusion the evidence run documented. Lines
inside SEARCH/REPLACE blocks are exempt, so markers quoted as content
(docs, the reference script) still apply. The preflight's path
rejection now carries the offending line, per proposal 2. Full suite
green: 277/277 agent tests plus 16 lisp tests; the replay suite
(`make test-ai`) covers the evidence run's two identical envelope
resends converting to SEARCH/REPLACE on the third send.

Goal:

- A Codex-formatted patch is rejected in one round: the error names
  the envelope, names the offending line, and states the form this
  tool accepts. The export-run bar — every form error specific
  enough to fix in exactly one round — currently fails for this
  envelope.

Evidence (trusted-commands run, 2026-12-05):

- Round 43 and round 45 sent the same patch starting
  `*** Update File: tools/ai/agent/state.h`. The preflight
  confinement check (`tool_patch_confined`, dispatch.c:281) printed
  `Patch blocked: *** Update File: tools/ai/agent/state.h resolves
  outside the workspace scope` — which names a path that *looks*
  workspace-relative to the model, while the actual defect is the
  `*** Update File: ` prefix.
- The tool result the model received was blunter still:
  `Error: the patch references a path outside the workspace scope.`
  — no offending line, nothing to act on. The identical resend
  follows naturally: the model cannot see which line failed.
- Only on the third attempt (round 47) did the model drop the
  envelope — by then as part of a 47k-token multi-file patch. The
  add-loop-guardrails.md prompt sentence about workspace-relative
  SEARCH/REPLACE form did not prevent the drift, and the export run
  showed the same envelope leaking once (7 patches, 2 rejected on
  form, one of them a `*** Begin Patch` envelope). This endpoint
  emits the Codex envelope often enough that the rejection must
  carry the fix.

## Proposals

1. Envelope detection in `tool_apply_patch` (tool.c): a small helper
   beside `conflict_marker_line` scans the patch for the Codex
   markers — `*** Begin Patch`, `*** End Patch`, `*** Add File: `,
   `*** Update File: `, `*** Delete File: ` — and rejects with the
   same dual-audience channel the other parse errors use
   (tool.status prints to the screen and reaches the model):
   `Error: the patch uses the Codex patch envelope ("<line>"); this
   tool takes SEARCH/REPLACE blocks instead: one path line relative
   to the workspace root, then '<<<<<<< SEARCH', the exact current
   lines, '=======', the replacement lines, '>>>>>>> REPLACE'.`
   The grammar reference for the Codex side is
   `libexec/python/apply_patch` (kept as a reference only — see
   Non-goals).
2. Offender in the preflight result (dispatch.c:281): when
   `tool_patch_confined` blocks, the tool result should carry the
   offending line, not only `references a path outside the
   workspace scope` — the screen already prints it; the model needs
   the same fact. This is the generic-path version of the same
   principle: an error the model cannot localize is an error it
   resends.
3. Tests: a patch with the `*** Begin Patch` / `*** Update File: `
   envelope is rejected naming the envelope and the marker, file
   untouched; a preflight block (bare `../escape` path line) returns
   the offending path to the model; ordinary SEARCH/REPLACE patches
   are unaffected.

## Non-goals

- Accepting or translating the Codex format. The agent is
  dependency-free static C11 and the reference script has neither
  workspace confinement nor an approval gate; the envelope is
  rejected, never executed. The script stays a grammar reference,
  not a runtime component.
- Detecting every foreign patch dialect — only the envelope this
  endpoint demonstrably emits.
