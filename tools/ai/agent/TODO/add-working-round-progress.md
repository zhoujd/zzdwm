# Show round and wrap-up progress in the working indicators

Status: done (2026-12-17) — landed as a direct maintainer edit. The
round and wrap-up counters ride every indicator that names a wait:
the tty heartbeat (both wordings), the TUI border, the F2 steering
row, and the per-request banner; the compaction fold's side request
keeps the roundless text it always printed. Full suite green on the
landed tree; publish followed.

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
  initial request publishes 1 with both limits (ai.c:2847), loop
  round k publishes k+1 (ai.c:2933), and a retry's `round--`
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
  the fold's roundless `[AI request active]` still parses (to an
  empty segment) rather than being missed.
- Every indicator splices the same segment: the tty wait heartbeat
  in both wordings (transport.c:1571, `[AI is working (Ns, round
  3/128, wrapup 3/16)]` / `[AI is reconnecting (...)]`, the erase
  width in steering.c widened to match), the TUI working border
  (tui.c:654) and the F2 composed row
  ` Live steering - AI is working (Ns, ...) ` (tui.c:704). Because
  the banner is reparsed per request, the border republishes each
  round without any new cross-process state.
- The compaction fold's side request is not a model round:
  `round_current = 0` before it (msg.c:1027) keeps the fold's banner
  and any wait during it at today's exact roundless text, and the
  turn loop republishes before its next request.
- Doc: doc/config.md gains the format paragraph (the worked example
  `AI is working (12s, round 3/128, wrapup 3/16)`, the capping, the
  omission, the fold's roundless wait); doc/endpoint.md's reconnect
  example shows the segment.
- Tests: the pty choreography pins re-pinned to the new heartbeat
  text; `test_waiting_heartbeat_counts_the_turns_rounds` (two model
  rounds on a slow response, asserting `round 2/128, wrapup 2/16`,
  and a second leg with `AI_WRAPUP_ROUNDS=0` asserting the pair
  gone); `test_tui_working_border_counts_the_round` (tmux, pinning
  the border's `round 2/128, wrapup 2/16`); the fold test pins the
  roundless banner (the round segment assertably absent); and the
  fresh-line banner test re-pins on `round 3/128, wrapup 3/16`.
