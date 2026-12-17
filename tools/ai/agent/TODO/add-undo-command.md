# Add a /undo command

Status: done (2026-12-16) — landed as a supervised split assign, the
supervisor taking phases 2 and 3 by hand after both agent runs stalled
on the compaction treadmill; the p1 engine bug that surfaced during the
takeover (a success branch not advancing its counters, so a popped slot
was re-examined) and the p2 relog-order bug that the strengthened
compaction test caught (tool_undo_relog walked newest-first, so a
post-fold --continue rebuilt the journal reversed and bare /undo
reverted the oldest patch) are the reason to keep an offline smoke and
an order-pinning test as the gate between every phase, not just the
suite.

Phase 1 landed 2026-12-16 (supervised split assign): the journal
engine — MAX_UNDO and the JournalEntry/UndoOp types (def.h, tool.h),
the record-at-success site with inverse derivation at record time, and
the reverse-order undo engine riding tool_apply_patch under an
undo_quiet flag (tool.c), the patch_ledger removal op and the
_undo/_undopop session-record writers (msg.c) — builds clean under
-Werror, full suite green. Designs the run discovered: a third op kind
(an empty-REPLACE hunk deleted lines, so its entry refuses naming the
file), MAX_UNDO_OPS 64 with over-limit patches journaled but marked
not invertible, and skip-not-truncate for records too wide to
double-escape.

Phase 2 landed 2026-12-16 (supervisor takeover): the wiring — /undo's
command surface in ai.c (bare/<n>/list parse, usage errors, the HUMAN
UNDID user messages, /new clearing the journal), tool_undo's touched
paths report, the list bound line and partial-failure summary, the
_undo/_undopop replay arms plus the compaction re-log in msg.c, the TUI
routing, and the "[undo" lint marker. Both assigned agent runs stalled
before their first patch (the fold treadmill: anchor bytes evicted each
fold, steers decaying after 4-6 of them), so the phase landed by hand at
the boundary, the first run's tree as takeoff point. The takeover fixed
the p1 counter bug above and two msg.c capacity bugs: the note buffers
allowed 2*MAX_PATH for touched lists that reach the journal's full
4*PATH_MAX, silently losing _undo records for ~10-file patches; both
now mirror the journal's reach. The ~2.5 MiB .bss the JournalEntry op
lists add is accepted (untouched pages are not resident); an
offset-into-entry->patch representation is the possible future shrink.

Phase 3 landed 2026-12-16 (same hand): docs and tests —
doc/commands.md gained the /undo surface, doc/sessions.md the
_undo/_undopop persistence story, test_agent.py the nine-test command
batch, test_session.py the four persistence tests, test_tui.py the
thoughts-pane capture. Writing the compaction test with two entries
caught the relog-order bug above: the one-entry shape had no order to
show, the fix is a for-loop over the stack bottom-up, and the test now
pins that bare /undo after a post-fold --continue reverts the newest
patch.

## Goal

- The human watched a patch land — approved it, even — and wants it
  back. Today: in a repo, `git restore` (the human can also steer the
  model to revert); outside a repo, nothing. The regret the agent
  itself caused, through the channel the agent itself owns, has no
  session-scoped remedy.
- apply_patch is that channel, and it is already the best-instrumented
  mutation the agent makes: whole-line SEARCH/REPLACE with exact-match
  semantics (request.c:189-206), rename-atomic saves (tool.c:501), and a
  worklog ledger recording every applied patch (msg.c:68-76, capped at
  msg.c:56-57). The undo is derivable from the patch itself: swap each
  SEARCH and REPLACE block and the inverse is exact — no snapshots,
  no filesystem walking, no new truth to maintain.
- The scope decision this brief pins: /undo reverts applied patches —
  nothing else. The all-channels-or-it-lies constraint from the
  roadmap set-aside is answered not by covering the terminal and job
  channels but by failing honestly: an inverse patch against a
  shell-modified file misses its SEARCH context and refuses, naming
  the file, exactly like any failed patch. Partial completion is
  reported ("reverted 2 of 3; <path> no longer matches — git is the
  full-fidelity undo").

## Proposal

- Journal: one entry per apply_patch call — the patch text verbatim
  (bounded by MAX_PATCH, tool.h:23) plus a typed op list derived from
  it: {edit: inverse blocks swapped} per hunk, {create: path} for
  empty-SEARCH hunks. A create is typed because the inverse of "empty
  SEARCH, content REPLACE" only empties the file — apply_patch never
  removes files (request.c:201) — so undoing a create is an unlink the
  journal performs itself, provenance the journal owns.
- Recorded at the apply site inside tool_apply_patch (tool.c:654),
  after the success that make it real, the same moment the worklog
  entry is written (msg.c:238 rides session_log_patch from there).
- Stack: MAX_UNDO 8 entries, no byte eviction (each entry is already
  MAX_PATCH-bounded; 288 KiB of static, beside the existing
  MESSAGE_SIZE-class statics), oldest dropped with depth reported —
  "[undo] stack holds the 8 most recent patches; older ones are git's
  to undo". A bounded honest depth beats an unbounded lying one.
- `/undo` at the [You] prompt: bare reverts the newest entry; `/undo
  <n>` the newest n; `/undo list` renders the stack in the worklog
  entry's shape (path, hunks, first line — the format_patch_entry
  style, msg.c:318). Reverting pops the entries and applies the
  inverses in reverse order through the ordinary apply path, so
  confinement (tool_patch_confined), atomic saves, and exact-match
  refusal all come free.
- No approval gate: the human typed it — the run.c:803 principle for
  `!` commands. It is a mutation with the strongest possible human
  intent.
- Truth maintenance, both sides:
  - The worklog must stop claiming what was reverted: patch_ledger
    (msg.c:86) gains a removal op for the popped entries — today it
    only ever evicts at the cap (msg.c:374-384) — so the
    "[patches applied this session]" pin (msg.c:91) stays truthful for
    compaction.
  - The model is told, not left to collide with stale context: a user
    message records it, the "HUMAN STEERING DURING TOOL EXECUTION"
    shape (dispatch.c:1024-1027) — "HUMAN UNDID: reverted the last <n>
    patches (paths)". The old tool results stay in messages[] as
    history; the corrected pin and the user message carry current
    truth.
- Persistence: a `_undo` session record per journal entry carrying the
  patch text, written beside `_patch` (session.c:591-619) and replayed
  into the stack on `--continue`/`--resume` under the same replay
  guards (session.c:423-431), so a resumed session can still undo
  what landed before the restart. The `_patch` records carry
  summaries, not patch text, so there is nothing to reuse. `/new`
  clears the stack with the rest.
- Modes: interactive and TUI (a backend slash command, typed lines
  already forward; a "[undo" prefix routes to the thoughts pane beside
  the "[force mode" and "[quiet mode" prefixes, tui.c:1221-1229).
  One-shot gets no /undo — every slash command is !one_shot-gated
  (ai.c:1462-1575 is the block it joins) and a one-shot run rewinding
  itself mid-flight has no human at a [You] prompt to ask.
- The command's own marker family "[undo" joins the lint MARKERS list
  the day it lands, per the pin-lint growth rule the worklog's "[patch"
  family already exercised (test/python/lint_pins.py:45-47,
  TODO/roadmap.md:192-200).

## The snapshot alternative, costed and rejected

The shape the roadmap actually set aside — workspace checkpoints — on
paper, as promised:

- Store: `<session_store()>/checkpoints/<n>/` (session.c:158), full
  workspace copy, `.git` excluded (a restore must never rewrite
  history), size-capped (a workspace above ~512 MiB refuses), evicted
  by age and count.
- Timing, the fatal question: before every mutation explodes the
  store; on demand (`/checkpoint`) demands the human anticipate
  regret, which is exactly when they do not need undo; before each
  round's first patch is an arbitrary boundary that misses multi-patch
  rounds.
- Restore semantics: overwrite everything plus delete files created
  since — an unconditional clobber of any shell edit between snapshot
  and undo, strictly less honest than an inverse patch that misses
  its SEARCH context and refuses by name.
- Net: a mini-VCS with worse failure semantics than git, in every repo
  the agent works in. The set-aside judgment stands for this form;
  the inverse journal is what ships instead.

## Residuals, deliberately left

- No model-facing undo tool: undo is the human's verdict on the
  agent's work; the model's own correction is another patch. The
  description-teaches-the-affordance rule does not apply because there
  is no affordance to teach.
- Terminal and job mutations stay irreversible outside git — stated
  in doc/sessions.md and in the partial-failure message, not concealed.
- The rebuild-from-messages alternative — pairing replayed
  apply_patch calls with their results to reconstruct the stack, no
  `_undo` records — is set aside: the pairing logic re-derives what
  the dedicated record states, and compaction dropping the message
  window while the transcript keeps every line makes the record the
  simpler authority, the `_tasks`/`_patch` precedent.
- An undo of an undo (redo) is set aside: `/undo` again after a
  mistaken `/undo` has the original patch in nothing — the
  transcript, yes, but the human can paste it back as an instruction.

## Implementation sketch

- def.h: MAX_UNDO 8; a JournalEntry {char patch[MAX_PATCH]; op list}
  with the ops derived at record time, not re-parsed per undo.
- tool.c: record inside tool_apply_patch's success path; expose the
  inverse application through the existing patch pipeline so
  confinement and atomicity are the patch code's, not a copy.
- msg.c: the ledger removal op; the stack render for `/undo list`.
- session.c: `session_log_undo` beside session_log_patch
  (session.c:591-619) and the replay arm.
- ai.c: the `/undo` command in the !one_shot block (ai.c:1216-1271),
  the HUMAN UNDID user message (dispatch.c:1024-1027 shape), `/new` clearing
  the stack.
- tui.c: the "[undo" prefix routing (tui.c:1221-1229).
- doc/sessions.md: the command, the channel scope, and the git recommendation
  for everything the journal does not own.

## Tests

- Round trip: a scripted apply then /undo — the file's content is
  byte-identical to the pre-patch state, the worklog pin in the next
  request no longer lists the reverted patch, and the HUMAN UNDID user
  message is in the next request body.
- `/undo 3` pops in reverse order; a create hunk unlinks the file it
  created; an empty stack says so; a full stack reports the bound.
- Honesty of failure: a shell edit between patch and /undo makes the
  inverse miss its SEARCH context — the refusal names the file, the
  sibling entries still revert, the run continues.
- Resume: the `_undo` records replay into the stack and /undo works
  after `--continue`; `/new` clears it.
- TUI: a tmux capture asserting the "[undo" lines land in the thoughts
  pane, borders stripped before matching.

Refer to: TODO/add-compaction-worklog.md for the ledger this must keep
truthful, TODO/add-atomic-patched-file-saves.md for the save semantics
the inverse rides, and TODO/add-ask-user.md for the other half of the
human-in-the-loop surface this rounds out.
