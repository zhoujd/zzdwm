# Show round and wrap-up progress in the working indicators

Status: done (2026-12-17) — landed as a direct maintainer edit. The
round and wrap-up counters ride every indicator that names a wait:
the tty heartbeat (both wordings), the TUI border, the F2 steering
row, and the per-request banner. Revised the same day from live
use: the first landing zeroed the round state for the compaction
fold's side request, and a real TUI session showed the result —
once the message window fills it stays full, so a fold runs before
nearly every request and the blank `AI is working (Ns)` border
dominated the turn (the round info visible only in the turn's
beginning, before the first fold). The fold now keeps the turn's
counter. Full suite green on the landed tree; publish followed.

Goal:

- A long tool-round run read as an opaque wait. Both working
  indicators named the elapsed seconds and nothing else — the tty
  heartbeat `[AI is working (Ns)]` (transport.c:1571) and the TUI
  border ` AI is working (Ns) ` (tui.c:654) — while a turn quietly
  climbed from round 1 toward `AI_TOOL_ROUNDS` (doc/config.md:17)
  and, past the advisory, the wrap-up budget. The usage line reports
  the round count only after each round completes (doc/endpoint.md,
  usage reporting), so mid-run the human cannot tell a healthy
  first round from a round-100 crawl.
- The two limits are already first-class configuration. What was
  missing was a publisher: nothing carried the in-flight round
  number out of the turn loop in ai.c to the three render sites.
- The ask, stated as the target text: `ai is working (Ns,
  cur/maxround, cur/maxwrapup)` — in the TUI border and in the tty
  heartbeat alike.

Proposal:

- One shared segment, one display rule. `round_current` (1-based,
  per turn, naming the response in flight), `round_limit`, and
  `wrapup_limit` live in the shared runtime-state module
  (state.h:63, state.c), written only from the main thread: the
  initial request publishes 1 with both limits (ai.c:2645), loop
  round k publishes k+1 (ai.c:2731), and a retry's `round--`
  republishes the same number. `round_progress_text`
  (util.c:576) renders the one segment both worlds splice in —
  `, round 3/128` and `, wrapup 3/16` — so tty and TUI texts are
  identical by construction.
- The wrap-up pair counts the same round number against
  `AI_WRAPUP_ROUNDS`, capped at the limit (16/16 past the advisory),
  and the pair is omitted entirely when the advisory is off — the
  indicator never implies a wrap-up budget that is not configured.
- The banner carries the segment so the TUI gets it for free. The
  per-request banner becomes `[AI request active, round 3/128,
  wrapup 3/16]` (util.c:589), and the TUI's marker scanner parses
  the bracketed segment out of it (tui.c:1296) into
  `ai_round_progress`, the same banner-parse bargain the `[jobs] `
  segment already makes — the TUI is a separate process and the
  printed line is its only channel. The scan is a prefix match, so
  a roundless banner (no round in flight yet, e.g. a resumed
  session whose window folds before the turn's first request) still
  parses, to an empty segment, rather than being missed.
- Every indicator splices the same segment: the tty wait heartbeat
  in both wordings (transport.c:1571, `[AI is working (Ns, round
  3/128, wrapup 3/16)]` / `[AI is reconnecting (...)]`, the erase
  width in steering.c widened to match), the TUI working border
  (tui.c:654) and the F2 composed row
  ` Live steering - AI is working (Ns, ...) ` (tui.c:704). Because
  the banner is reparsed per request, the border republishes each
  round without any new cross-process state.
- The compaction fold runs between the turn's rounds k and k+1, and
  it deliberately leaves the round state as the turn left it
  (msg.c:1022-1027): the fold's banner and wait keep the segments —
  the counter reads the rounds the turn has consumed, holding at k
  until the loop's next request advances it to k+1. The first
  landing instead zeroed the state for the fold (a side request is
  not a model round), which read as the info being lost: a full
  window folds before nearly every request, so the blank wait
  dominated a mature turn. `0` now only means no round has been
  requested yet this process, which the segment renderer drops.
- Doc: doc/config.md gains the format paragraph (the worked example
  `AI is working (12s, round 3/128, wrapup 3/16)`, the capping, the
  omission, the fold holding the consumed count); doc/endpoint.md's
  reconnect example shows the segment.
- Tests: the pty choreography pins re-pinned to the new heartbeat
  text; `test_waiting_heartbeat_counts_the_turns_rounds` (two model
  rounds on a slow response, asserting `round 2/128, wrapup 2/16`,
  and a second leg with `AI_WRAPUP_ROUNDS=0` asserting the pair
  gone); `test_tui_working_border_counts_the_round` (tmux, pinning
  the border's `round 2/128, wrapup 2/16`); the two fold tests pin
  the carried segment (`test_auto_compaction_fold_is_announced_…`
  asserting `round 1/128` in the fold window, and
  `test_auto_compaction_fold_keeps_the_midturn_round` asserting
  `round 11/128, wrapup 11/16` for a mid-turn fold of a 12-round
  tool turn); and the fresh-line banner test re-pins on
  `round 3/128, wrapup 3/16`.
