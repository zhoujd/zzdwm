# Reject The Codex Patch Envelope By Name

Status: proposed (2026-12-05) — evidence from the supervised run that
implemented add-trusted-commands.md: the first two patch requests
(rounds 43 and 45) both carried the Codex patch envelope and were
rejected with messages that never named it, so the model resent the
identical malformed patch before dropping the envelope on the third
attempt.

Goal:

- A Codex-formatted patch is rejected in one round: the error names
  the envelope, names the offending line, and states the form this
  tool accepts. The export-run bar — every form error specific
  enough to fix in exactly one round — currently fails for this
  envelope.

Evidence (trusted-commands run, 2026-12-05):

- Round 43 and round 45 sent the same patch starting
  `*** Update File: tools/ai/agent/state.h`. The preflight
  confinement check (`tool_patch_confined`, ai.c:793) printed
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
2. Offender in the preflight result (ai.c:793): when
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
