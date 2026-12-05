# Add Trusted Command Prefixes

Status: done (2026-12-05) — implemented by a supervised agent run
(six patches, ~275 lines with tests); its own verification was cut
short when a foreground suite command hit the 600 s timeout and ended
the one-shot run (TODO/keep-one-shot-alive-after-command-timeout.md),
but a supervised verification confirmed the green build, all four new
tests, and the full 274-test suite in 1362 s. Both open questions
resolved as proposed: first-word matching, and steering (`e`/`s`)
cannot add trust — only a deliberate `t` does. The shipped version
also handles two edges the sketch left open: a first word longer
than the entry limit runs that command once without recording it,
and a full list does the same.

Goal:

- A scoped answer to the prompt fatigue `f` causes today: `f` flips
  the global `full_access` flag for the whole run, and
  `run_command_decision` then skips every gate — all-or-nothing by
  design. Delegating "you may run `grep` freely" deserves something
  between per-command `a` and permanent `f`.
- The human keeps the veto: a new `t` answer at the command prompt
  trusts this command's first word for the rest of the session;
  anything outside the list still prompts exactly as now.

Implementation sketch:

- `state.c` gains `trusted_prefix` storage beside `full_access`
  (state.c:8): a fixed array of 16 entries, first word plus length,
  in-memory only. Persistence is deliberately out of scope for the
  first cut — a trust list that survives restarts is a config-file
  feature, not a session feature, and can ride the `~/.ai/config`
  template later.
- `run_command_decision` (run.c:554) consults the list before printing
  the prompt and runs the command immediately with a `[trusted]`
  line, mirroring how full-access commands report today. The
  workspace validation and the Landlock setup (run.c:139) still run —
  trusted skips the human, never the sandbox.
- Matching rule: the first whitespace-delimited word equals a trusted
  entry, and the line contains no `;`, `&&`, or `||` — a compound
  command always prompts as today, so trusting `grep` cannot launder
  `rm`. Pipes are allowed; a trusted `grep` may still feed `head`.
- New prompt letter in both frontends: `a allow, e edit, s steer,
  n no, t trust, f force all, q quit` (the run.c prompt and the TUI
  decision line, tui.c:870). `t` records the first word of the
  command being approved — after an `e` edit, the edited command's
  first word. `t` on an already-trusted word is a no-op allow.
- `/untrust` with no argument clears the list, `/untrust <word>`
  drops one entry; `/help` gains the line. Under full access the list
  is simply not consulted, and `apply_patch`/`stop_job` keep their own
  gates (`run_patch_decision`, `run_stop_decision`) untouched.
- Roughly 90 lines across state.c, run.c, and the two frontends.
  Tests: `t` then a second matching command runs with no second
  prompt; a non-matching command still prompts; compound commands
  never match; `/untrust` restores prompting; the TUI prompt shows the
  new letter.

Open questions:

- Match granularity: first word (proposed) or the full literal command
  string? Full-string matching is safer but useless for `git log`
  variations; first-word is the useful middle and matches how the
  human reads the prompt.
- Should steering (`e`/`s`) be able to add trust? Proposed no — trust
  stays a deliberate single-key decision at the moment of approval.
