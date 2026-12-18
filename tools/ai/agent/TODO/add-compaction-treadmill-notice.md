# Add a compaction-treadmill notice

Status: done (2026-12-18) — implemented through the supervised run
add-treadmill-notice-2, delivery reshaped in maintainer review. The
stated design calls: recurrence is a second automatic window loss
inside the COMPACTION_MIN_ROUNDS gap (no new constants — the rate
limit's own quiet span is the bar); both overflow arms feed it, a
fold that succeeded and a plain drop; detection lives in msg.c
beside the arms. Delivery rides the request builder as a one-shot
pinned block behind the summary and ledger it names
(msg_append_context), at most once per session, msg_clear re-arming
fresh sessions; a manual /compact never passes through msg_add's
arm and never counts — pinned by
test_treadmill_notice_ignores_a_manual_compact alongside the
recurrence test. The review finding that reshaped delivery: the run
landed the notice as a turn-loop window message, but the window is
full by definition when the latch trips, and make test never runs
test_ai.py — the supervisor's test-ai gate drove the fold worked
example to a changed outcome (the notice's message slot itself
evicted a live read turn, and the second fold no longer fit the
scripted session). Pinned delivery costs no window slot; the fold
arithmetic is untouched. Assignment record: attempt 1 died of an
endpoint 503 with zero patches; attempt 2 landed the code and a
green full suite (2679s, both new tests in test_agent 129) and then
the treadmill ate its own bookkeeping tail — 20 folds + 92 drops
ending in a one-word final response — so the supervisor took the
Status, roadmap, gates, and the delivery fix. The run's own death is
the condition this notice names; it could not fire in that session
because the running binary predates the fix.

Goal:

- The round budget has a wrap-up notice for pacing — add_wrapup_notice
  (ai.c:446-478) firing behind at-most-once flags at ai.c:1069-1078 —
  but context has no analog: nothing signals the fold treadmill until
  the terminal "error: empty final response, compacted ×%d" (ai.c:625,
  in process_response), which fires only when the run is already dead.
- Six supervised runs (2026-12-17..18), counts from the run logs:
  slim-ai-p1 folded 8 times over ~27 rounds — the code landed at round
  ~17 and the run still died of context exhaustion before its gates;
  slim-ai-p2 stalled with zero patches (killed round 21; a --continue
  steer on it died round 3); slim-ai-p2b with a forcing directive, zero
  patches, killed round 13; slim-ai-p3 had the anchor discipline stated
  up front and a third of the span, still 56 rounds, 12 folds, zero
  patches, died mid-response at the context floor — the treadmill is
  scale-blind; slim-ai-p4 landed all its code across ~50 rounds, then
  treadmilled to death (round 64, 14 folds, endpoint timeout) with
  suite and bookkeeping undone. The treadmill kills tails, not only
  whole runs: an early "wrap up now" is exactly what the p1/p4 shape
  needed — code landed, gates lost.
- The treadmill's mechanics: the fold fires inside msg_add (msg.c:296)
  whenever the window is full (MAX_MESSAGES 24, msg.c:24) and the rate
  limit allows (COMPACTION_MIN_ROUNDS 4, msg.c:26); when the rate limit
  blocks the fold, the same loop plain-drops the oldest turn
  (msg_drop_oldest, msg.c:245, called at msg.c:324) instead. Heavy
  pinned state — read ledger, task list, pinned summary — leaves each
  fold little headroom, so the window re-saturates within a round or
  two and the overflow fires again at the first opening.
- A gap the logs exposed: drops are invisible to every counter.
  compaction_count (msg.c:41) increments only on fold success
  (msg.c:1117); msg_drop_oldest increments nothing. In slim-ai-p4 the
  terminal error said "compacted ×14" while 83 window-overflow events
  had occurred (14 folds + 69 drops); in slim-ai-p3, 12 folds + 48
  drops over 56 rounds. A detector keyed to compaction_count alone
  would miss more than half the treadmill.

Proposal:

- A recurrence condition, not a count: the notice fires when overflow
  events recur within a recent window (N folds-or-drops within M
  rounds — the exact N and M are the run's call, informed by the table
  above: p1's 8+35 in ~27 rounds and p4's 15+69 in 64 are treadmill;
  a session that folds twice and recovers is not). Cumulative
  compaction_count would fire once per session and never re-arm; the
  detection state must see recency. The round clock is response_rounds
  (msg.c:114, incremented in msg_record_usage, msg.c:952).
- The detection point is the overflow block itself: msg_add's
  rate-limited fold (msg.c:302-320) and its plain-drop loop
  (msg.c:321-327) are the only places an overflow happens. How the
  recency state is held (a small ring of recent overflow rounds, a
  count-at-arm baseline, or something cleaner) and whether the
  detector lives in msg.c (which owns the data) or is exposed as a
  narrow predicate the turn loop polls (which owns the precedent) are
  genuine design calls. The accessor style is settled either way:
  narrow functions in msg.h, msg_compaction_count (msg.h:78) is the
  existing example — never externs.
- Delivery exactly like the wrap-up notice: one user-role SYSTEM NOTICE
  via msg_add_text (msg.c:338, declared msg.h:44), wording that names
  the condition (the context refills immediately after every fold;
  pinned reads and survey state leave little headroom) and the remedies
  the terminal error already states — land what is finished now, prefer
  narrow verified steps, the session survives and the supervisor can
  resume with --continue on a narrower task. Plus a print_formatted
  supervisor line (the "[wrap-up notice sent after %d tool rounds]"
  style, ai.c:471) so monitoring sees the trajectory in the run log
  while steering can still help.
- At-most-once semantics like the wrap-up flags (ai.c:1003-1004):
  fire once per crossing. Whether it re-arms — after enough quiet
  rounds, or never within a session — is the run's call, pinned with a
  test either way.

Residuals, deliberately left:

- Not a throttle: the notice changes no fold behavior, window size, or
  rate limit. The fold itself is correct; the missing piece is
  visibility. Widening COMPACTION_MIN_ROUNDS or MAX_MESSAGES is a
  separate experiment with its own evidence bar.
- The manual /compact command (ai.c:1362-1370, msg_compact then
  msg_note_compaction) is pacing on purpose — a user asking for a
  fold is not a treadmill. Whether its folds count toward recurrence
  is a small design call; state the choice in the brief's Status when
  done.
- The terminal error (ai.c:625-627) stays as-is: the notice aims to
  fire rounds before it, not replace it. If the notice lands, the
  error remains the uncaught-failure backstop.
- Counting drops toward recurrence means a drop-heavy but productive
  session could fire the notice. That is acceptable: the remedies are
  advisory, the same bargain the wrap-up stall clause makes
  (ai.c:456-459).

Implementation sketch:

- Recency state in msg.c beside the existing statics (msg.c:40-41),
  updated at both overflow arms: the fold-success path
  (msg_compact's success return, where msg.c:1117 sits) and the
  plain-drop path (msg_drop_oldest, msg.c:245-259). Expose a
  predicate and whatever arming state the design needs through msg.h.
- The notice text and supervisor line in the add_wrapup_notice style
  (ai.c:446-478): one function, one msg_add_text ("user", message, 0)
  delivery, one print_formatted line. The firing site mirrors
  ai.c:1069-1078 if the turn loop polls, or sits in the msg.c arm that
  detects the crossing.
- Tests in test_agent.py: the harness already scripts the internal
  compaction request (harness.py:248-251, a canned reply on a separate
  hold so script alignment survives the fold) and
  test_read_ledger_carries_multi_file_reads_through_compaction
  (test_ai.py:276) is the worked example of driving automatic folds —
  its two-folds-before-session-end shape is at test_ai.py:379-393.
  Drive overflow recurrence past the threshold and assert the notice
  text reaches the model, the supervisor line reaches the run log, and
  the at-most-once (and re-arm, if chosen) semantics hold; a
  below-threshold session asserts silence.

Bookkeeping:

- This change is additive in ai.c and msg.c: inserts shift every
  ai.c:NNN / msg.c:NNN citation below the insertion point by the
  insert count. lint_pins.py only fails past-EOF cites, but honest
  anchors track the construct: re-point citing TODO docs in the same
  change, old→new shift = inserted-line count.
- The maintainer commits and publishes: do not commit, tag, or push,
  and do not run build.sh. Leave every change in the working tree.
  Set the brief's Status line to done with a summary when the suite is
  green.
