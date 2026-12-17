# Rename apply_patch to search_replace

Status: done — implemented 2026-12-16, full suite green (434 tests
across nine files); the classifier alias was removed the same day at
the user's call — `apply_patch` is now fully retired, not aliased.
The wire name is `search_replace` everywhere the model reads it: the
schema entry (request.c:189), the run_terminal_command pointer (request.c:257),
the --no-shell refusal (dispatch.c:769-771), the streamed-argument recovery
(dispatch.c:987-990), the unsupported-tool list (dispatch.c:1006-1008), and the three
prompt bullets (prompt.c:22, 34, 37). A resumed model imitating an
old transcript and re-calling `apply_patch` gets the unsupported-tool
refusal naming search_replace — a self-correcting one-round recovery
— and a plugin may now register the retired name as its own, since
classify no longer claims it. Reaching that refusal for non-command
arguments needed a parse fix that fell out of the removal
(toolcall.c:376-387): an unknown name now skips the command-shaped
parsers entirely — parsing its arguments would either fail and let
ai.c's -1 fallback rewrite the call as a malformed terminal command,
hiding the name the model used, or pretend a command rode in — so
every unknown-name call keeps its own name and gets the listing,
whatever its argument shape. That refusal leg is pinned by
test_tools.py's unsupported-name test; the schema pin asserts the
default-flags tools array carries `search_replace` and never
`apply_patch`. README and the supervisor skill's pacing metric name
the new tool. Design and rationale below are as settled 2026-12-15
against the post-ask-user tree (7b693d2); the incident stands as the
reason the rename was worth its churn: the current name is OpenAI's
Codex/SWE-bench tool name: the weights fire the `*** Begin Patch`
prior on every fresh run's first patch attempt, beating both the
schema's worked example and the prompt bullet that forbids the
envelope — only the rejection error recovers it, at the cost of a
round plus recovery reads, on every run, forever, because nothing
in a session retrains the weights.

## Goal

- b10f11d already built the detector (`tool_patch_codex_markers`,
  tool.h:103-106) and the teaching rejection because runs kept
  emitting the envelope: the symptom was treated, the trigger kept.
- The ask-user run (2026-12-15) proved the prior beats instructions:
  the first patch attempt was a Codex envelope despite
  prompt.c:34-36 ("never '*** Begin Patch' or unified diffs") and
  the schema's full worked example (request.c:189-206). Both lost to the
  name; the error message won. One channel (the name) fighting the
  other two (schema, prompt) is a design defect, not a flake.
- The lesson generalizes: never name a tool after a famous tool with
  a different wire format. The name is the strongest prior channel a
  schema has; it must agree with the format the tool accepts.

## Proposal

- Wire name `search_replace`: self-describing — the name itself
  teaches the marker vocabulary — and unclaimed by any famous tool.
  `edit_file` was rejected (generic; the Claude prior is
  old_string/new_string JSON), `str_replace_editor` rejected
  (Anthropic's SWE-bench harness name, same JSON prior).
- Classifier dual-name (the name→kind chain, classify_tool_call at
  toolcall.c:131, the apply_patch branch at toolcall.c:141): both
  `search_replace` and `apply_patch` resolve to TOOL_APPLY_PATCH. Old
  transcripts replay tool_calls naming `apply_patch`; with the alias
  a resumed model that re-calls the old name executes normally
  instead of hitting an unsupported-tool refusal about its own
  history. A prior-driven envelope body still gets the content-level
  rejection with the teaching error — the name channel stops being
  adversarial while history stays truthful.
- The schema advertises only `search_replace` (request.c:189-206). A test
  pins that the request body's tools array never carries
  `apply_patch`.
- Internal names stay (TOOL_APPLY_PATCH, handle_apply_patch,
  tool_apply_patch, tool_patch_*): only wire strings and model-facing
  text change.
- Model-facing text updates: the prompt.c patch bullets (prompt.c:22,
  26, 34-39), the run_terminal_command schema's "apply_patch instead"
  sentence (request.c:257), the --no-shell refusal listing (dispatch.c:769-771),
  the streamed-argument recovery message (dispatch.c:987-990), the
  unsupported-tool listing (dispatch.c:1006-1008), README's patch-tool docs, and
  any test or lint pin naming the tool. The rejection error text
  stands — it already teaches the SEARCH/REPLACE resend. The wrap-up
  notices name no tool (patch is a noun there) and stay.

## Residuals, deliberately left

- No transcript migration: the alias covers resume; jsonl history
  stays as written.
- Completed TODO briefs keep their historical mentions — they are
  records, not living docs.
- The envelope detector and its rejection stay: the alias means a
  prior-driven call can still arrive with an envelope body, and the
  teaching error remains the last line of defense.

## Implementation sketch

- toolcall.c: `search_replace` joins the name→kind chain
  (toolcall.c:131) mapping to TOOL_APPLY_PATCH beside the aliased
  `apply_patch` entry (toolcall.c:141).
- ai.c: the schema name string (request.c:189); audit every model-facing
  string naming apply_patch and swap to search_replace.
- prompt.c: the patch-discipline bullets (prompt.c:22, 26, 34-39)
  name search_replace; the joined strings re-verified, not the lines
  (fragments carry trailing spaces).
- test/python: pin the schema (tools array carries search_replace,
  never apply_patch, under default flags); classifier-alias test (a
  call named apply_patch with a valid SEARCH/REPLACE body executes
  and patches); envelope rejection still teaches; prompt string pins
  refreshed in lint_pins.py's marker list.

## Tests

- Schema pin: captured request body's tools array contains
  `search_replace` and not `apply_patch`, under default flags.
- Alias: a scripted apply_patch call with a valid SEARCH/REPLACE
  body executes and patches — the old-transcript resume shape.
- Envelope: a `*** Begin Patch` body still gets the rejection
  naming the SEARCH/REPLACE resend.
- Resume smoke: --continue on a session whose history carries
  apply_patch calls goes on working (covered by the alias leg).
- lint_pins.py green after the prompt/notice string updates.

Refer to: b10f11d for the detector-and-rejection landing this
supersedes at the trigger level, the ask-user run log
(/tmp/ask-user-run.log, the rejection at the first patch attempt)
for the incident, and TODO/add-ask-user.md for the landing whose
prompt.c changes these anchors were refreshed against.
