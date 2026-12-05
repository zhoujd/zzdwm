# Loop Guardrails From The Export Run

Status: done (2026-12-05) — evidence from the supervised run that
implemented add-markdown-export.md: 90 model rounds, ~2.5 h wall,
687k in / 347k out tokens, 5 applied patches, 2 rejected patches,
20 compactions, and a green 267-test suite afterwards.

All five proposals shipped, two refined on contact with the code:

- The conflict-marker lint allows the exact `<<<<<<< SEARCH` and
  `>>>>>>> REPLACE` lines as content (documentation and fixtures
  legitimately carry them) and flags any other `<<<<<<<` / `>>>>>>>`
  prefix plus a bare `=======` line; the rejection names the hunk, the
  patch line, and the rendered marker.
- The job output tail reads the last 1 KiB of the job log file each
  job already spools (job_spawn appends combined stdout/stderr there)
  instead of an in-memory ring — the same bounded tail with no new
  state to age out. `job_status` without an id folds the last four
  lines of each running job into the listing for the model and onto
  the screen; with an id it keeps the fuller tail it always had.

Goal:

- Close the two feedback loops that run exposed: the
  one-bulk-patch-then-repair loop around writing code, and the
  healthy-job-killed-as-deadlock loop around watching long commands.

## Evidence

- Recon was exhaustive and interleaved (47 file reads, 37 commands),
  then a single +300/-16 patch carried implementation and tests
  together. That one patch cost three repair rounds before any test
  ran: leaked conflict-marker lines in ai.c (caught only by the
  build's version-control-marker check), an implicit declaration, and
  a fortified -Werror snprintf trap.
- 2 of 7 patch requests were rejected on form: a `*** Begin Patch`
  envelope, and a correct block sent against `ai.c` instead of the
  workspace-relative `tools/ai/agent/ai.c`. Each error message was
  specific enough to fix in exactly one round — the property every
  new check below must match.
- The full suite ran as a job piped through `| tail -8`, so the
  harness's `[progress] N/267` lines never reached the agent;
  job_status shows only the command line and elapsed seconds. At
  ~14 minutes — 1 s CPU, no child processes, the main thread parked,
  all normal for the sleep-heavy pty and retry tests — the run
  concluded a harness deadlock, killed the job (~900 s against a
  ~1360 s healthy duration), re-ran under a 300 s watchdog that
  truncated the suite at test 71 of 267 by construction, and closed
  reporting the suite "can't complete end-to-end on this machine." A
  verification run completed all 267 tests in 1361 s.
- task_state held the 5-task plan across 20 compactions without drift
  (7 updates; statuses and the next-actionable footer always
  current) — no change proposed there.

## Proposals

1. Conflict-marker lint in apply_patch (tool.c): before writing a
   patch, scan its added lines for `<<<<<<< ` and `>>>>>>> ` prefixes
   and reject naming the marker and its line number. The build's
   marker check caught this only after a full request round-trip; the
   lint answers in the same round. `=======` alone stays legal — it
   is the block separator.
2. One prompt sentence for patch form (prompt.c): paths are relative
   to the workspace root and blocks are `<<<<<<< SEARCH` /
   `>>>>>>> REPLACE`. Both rejected patches were form errors this
   sentence prevents outright.
3. One prompt sentence for patch size: land the smallest patch that
   completes one coherent change, and run the build before writing
   the tests and docs around it. Splitting the +300 patch into code
   and tests would have put the build check between them and folded
   three repair rounds into the normal flow. Trade-off: more small
   rounds versus fewer repair rounds — on a 1–2.5 min/round endpoint
   the split wins.
4. Bounded job output tail (jobs.c): keep each job's combined output
   in a small in-memory ring (8 KiB) and have job_status print the
   last few lines. With `[progress] 158/267` visible, the deadlock
   reading never forms. In-memory only — no `.ai/` writes, the
   ephemeral default is unchanged.
5. Document the suite baseline (README): `make -C tools/ai/agent
   test` runs 267 tests in roughly 20–25 minutes and prints
   `[progress]` every tenth; prefer the makefile target over invoking
   unittest directly (the direct attempt in the run cost a round to a
   module-path error, and the `| tail` pipe hid the progress lines
   that would have prevented the misdiagnosis).

## Non-goals

- The specificity of the existing malformed-patch and scope errors —
  that bar is what the new lint messages must match, not change.
- Any change to task_state or compaction pinning (evidence above).
