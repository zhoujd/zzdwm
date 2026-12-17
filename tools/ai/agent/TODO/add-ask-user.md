# Add an ask_user tool

Status: done — implemented 2026-12-16, full suite green. One `question` string in, one
line of human answer back as the tool result, riding the same reader
every approval prompt uses (steering.c:553-605), so all three channels —
interactive stdin, one-shot /dev/tty, the TUI's piped stash — come free.
Headless runs get a graceful tool error instead of the abort approvals
take, subagents are refused, and `--full-access` does not suppress it:
the supervised `--full-access -e` run is the point. On by default,
with `--no-ask` at startup and the `/ask` toggle at runtime for the
runs where a question would only hang.

## Goal

- The system prompt already orders the model to "Stop and ask before
  using sudo, modifying /etc, /usr, or /var, restarting services, or
  taking destructive, ambiguous, or out-of-scope actions"
  (prompt.c:61-63, mechanism-neutral by design since the 2026-12-14
  prompt restructure) — but no mechanism exists to
  ask mid-run. The only channel is ending the turn with a question in
  prose, answered at the next [You] prompt a round later; interactive
  mode buries it under streamed tool output, and one-shot mode forbids
  it outright (prompt.c:70-77): "no follow-up answer will arrive" and
  "Do not end with questions or requests for confirmation". So exactly
  the runs where a wrong guess
  costs most — a supervised `--full-access -e` run about to delete or
  rewrite — are the runs told to guess.
- The machinery for a mid-run human question already exists and is
  battle-tested: every approval prompt flows through
  steering_read_interactive_line (steering.c:553-605), which picks its
  channel per mode — stdin when interactive, /dev/tty when one-shot
  stdin is piped (steering.c:560-569), the piped-line stash the TUI
  writes when the backend is piped (steering.c:601-604). ask_user is
  one more consumer of that reader, not a new channel.
- The one-shot notice and this tool reconcile cleanly: ending the final
  response with a question stays forbidden — a one-shot run still
  carries to completion — but a genuine mid-run blocker gains a
  sanctioned asking path that fails safe when no human is reachable.

## Proposal

- Tool `ask_user`: one required `question` string, one line of answer
  returned as the tool result. Its description carries the discipline
  verbatim, supplied by the maintainer with this brief: "Only call
  ask_user when a request has genuine architectural ambiguity or
  destructive trade-offs. For clear tasks, act immediately. Before
  editing 3+ files, populate task_state with dependency-ordered steps
  and put target files/functions in notes." — plus the failure
  contract: when the tool reports no human is reachable, choose the
  safest reasonable course and state the assumption. No call-count cap:
  the round budget (AI_TOOL_ROUNDS), the human's own answers, and the
  description are the brakes, in the house pattern where the tool's own
  description is where the model learns the affordance.
- Wire form and bounds: `question` bounded MAX_ASK_QUESTION 2048 in
  def.h beside MAX_COMMAND (def.h:43); the answer bounded MAX_LINE
  (util.h:17). An oversize question fails with the MAX_TASK_TITLE-style
  error naming the bound, never truncation.
- Mode matrix, every row through steering_read_interactive_line:

```
 stdin a tty (interactive, or one-shot typed at a terminal)
   question + "[answer]: " print and read on that terminal
 one-shot, stdin piped, /dev/tty present
   prompts to stdout, answer from /dev/tty (the approval routing)
   — the supervised `--full-access -e` shape
 one-shot, no /dev/tty
   tool-result error: no human reachable, round continues, run
   survives — deliberately NOT the -1 abort the approval loop takes
 TUI backend (stdin and stdout both piped)
   "\n[AI asks]: <question>" then the fixed prompt "[answer]: ",
   exact-matched by the TUI, single-line input, answer on the stash
 subagent (AI_SUBAGENT=1)
   not registered; a call that slips through gets a refusal result
```

- Full access never suppresses ask_user. `f` and `--full-access`
  answer "the machine may act", not "the human's judgment is
  redundant"; every other human gate bows to force mode, so this must
  be pinned by a test or the primary use case dies with the first `f`.
- On by default, off by `--no-ask`: the `--no-shell`/`--no-lisp-tools`
  shape (cli.c:417-420, accessors at cli.c:565-573) — a static the
  request builder consults when the schema is assembled, so the model
  never sees a tool it cannot productively call. The rationale is the
  answer read's deliberate lack of a timeout: a tty-attached but
  unattended run — a detached terminal, a supervised run left alone —
  hangs on a question where a headless run fails safe; `--no-ask` is
  the escape hatch. Interactive sessions toggle at the [You] prompt
  with `/ask`, the `/force` and `/quiet` shape (ai.c:1468-1483): on
  and off both ways, since re-enabling when the human returns is the
  useful half, echoing "[ask mode is now ON; the model may ask
  questions]" / "[ask mode is now OFF]" routed by the "[quiet mode"
  prefix precedent (tui.c:1221-1229). `/ask` is the precise remedy
  when a model over-asks — distinct from `f`, which by the rule above
  never touches this gate, so the toggle is the only off switch.
  Subagent propagation is moot: children never carry the tool.
- One constraint the opt-out adds: no prompt sentence may name a tool
  the run does not carry. The ONE_SHOT_PROMPT carve-out and the
  "Stop and ask" mechanism pointer ride the tool-presence condition —
  a second static variant or an appended sentence — and with the tool
  absent, "Stop and ask" stays mechanism-neutral: interactive mode can
  still end a turn with a question the next [You] prompt answers.
- Subagents are refused: the tool is not registered when
  subagent_depth (the task-tool precedent, request.c:320-321), and a call
  that resolves anyway gets the dispatch.c:617-620-style refusal result.
  The asymmetry with terminal-mode subagent approvals — which do route
  through /dev/tty — is deliberate: an approval guards one specific
  exec the human must see, while a subagent question means the
  delegation prompt was under-specified, and parallel task children
  blocking on the same tty would interleave
  (TODO/add-subagents.md:25-31 is the routing analysis this mirrors).
- No timeout, no echo: the human thinks as long as they think and
  approval prompts block the same way; `-t` is a command timeout and
  does not apply. The question prints even in quiet mode — it is
  addressed to the human, like approval prompts, and print_quiet's
  folding is for tool output. The question is model text bound for the
  terminal, so it rides print_labeled_data (util.c:433) and its
  control-byte sanitization; the answer is human text bound for the
  model, a bounded copy into the tool result.
- A bare Enter or EOF is an answer, not an abort: the result says the
  human declined to answer and the model should pick the safest
  reasonable course and say so. Ctrl-C stays the abort.
- A pending steer does not suppress the question: the steer buffer and
  the answer are separate turns of the same human, and the shared
  reader keeps their order the way it already orders approval answers
  against live steering.
- prompt.c: the base strings stay mechanism-neutral and tool-name-free
  (settled with the maintainer, 2026-12-14): two appended addenda —
  ASK_ADDENDUM after the system prompt and ONE_SHOT_ASK_ADDENDUM after
  ONE_SHOT_PROMPT — are concatenated at the request-assembly call site
  (ai.c:239-242) only when the tool is registered, so "no prompt
  sentence names a tool the run does not carry" holds by construction.
  The addenda carry the mechanism (ask through ask_user) and the
  carve-out: ask_user is the one sanctioned mid-run question channel,
  failing safe when no human is reachable; "Do not end with questions"
  stands for the final response (prompt.c:70-77, itself restructured
  into the sectioned bullet form on 2026-12-14).

## Residuals, deliberately left

- No options array: the question lists choices in prose and the answer
  is free text. One string in, one line out keeps the TUI contract at
  one new fixed prompt string and the parser at one field. Revisit
  only if supervised runs show models formatting choices badly.
- Single-line answers: a detailed answer is the [steer] reader's
  multiline shape, deliberately not duplicated here; a question that
  needs a long answer is usually a task-notes conversation.
- The answer rides messages[] like any tool result, so compaction can
  fold it; the summarize request sees it, and if supervised runs ever
  show a folded answer getting lost the remedy is task notes, not a
  new ledger.
- The near-duplicate task_state discipline — the description's "3+
  files" against prompt.c:57-59's "4+ steps" — is accepted: two tools
  teaching adjacent disciplines, the ask_user one framing task_state
  as the alternative to asking.

## Implementation sketch

- tool.h: TOOL_ASK_USER in the ToolKind chain (tool.h:36-49) and
  `char question[MAX_ASK_QUESTION]` in ToolCall (tool.h:51-69); the
  bound in def.h.
- toolcall.c: the name→kind entry (toolcall.c:122-150) and a
  parse_ask_arguments shaped like parse_task_arguments
  (toolcall.c:253-266) — one required string, valid when non-empty and
  within the bound.
- ai.c: the schema entry inside the always-present block (request.c:338-356
  — available under --no-shell, it is in-parent like task_state; not
  registered when subagent_depth); handle_ask_user in the handlers
  table (dispatch.c:892-908); the unsupported-tool listing gains ask_user
  (dispatch.c:1005-1008).
- The handler: print "\n[AI asks]: " + question through
  print_labeled_data; answer via steering_read_interactive_line with
  the fixed prompt "[answer]: "; probe headlessness first — one_shot
  with piped stdin and no /dev/tty returns the no-human error result
  and the round continues, deliberately not copying the approval
  loop's -1-abort semantics (run.c:868-944); EOF or an empty line
  returns the declined sentinel.
- tui.c: "[answer]: " joins is_agent_prompt (tui.c:1110-1120),
  partial_is_prompt (tui.c:1070-1090), agent_prompt_hint
  (tui.c:1122-1142), and handle_agent_prompt as single-line input
  (tui.c:1561-1577); a "[AI asks]" prefix routes to the thoughts pane
  in display_agent_line (tui.c:1221-1229). One new fixed string keeps
  the exact-match contract whole.
- cli.c: `--no-ask` beside `--no-shell` — the static (cli.c:22-23),
  parsing (cli.c:417-420), accessor (cli.c:565-573), and usage line
  (cli.c:49-50); `ai tui` forwards the flag to the backend argv where
  the other flags ride (tui.c:1540-1551). The `/ask` toggle sits in
  the !one_shot command block in the /force and /quiet shape
  (ai.c:1468-1483).
- doc/: the tool list, the mode matrix rows, `--no-ask` and `/ask`,
  and the one-shot ask_user fallback (doc/one-shot.md:37-41) — piped
  stdin asks through /dev/tty, and without a terminal the question
  fails safe to the model.

## Tests

- pty harness (test_agent.py:5-81, the claim_pty_controlling_terminal
  precedent): a fake-endpoint one-shot run whose scripted response
  calls ask_user; the answer typed on the pty lands in the next request
  body as the tool result and the final response uses it. Repeat with
  --full-access to pin that force mode does not suppress the question.
- Interactive piped: run_agent with the answer on stdin (the
  test_agent.py:636 prompt-feeding pattern) — the prompt line prints
  whole and the piped answer rides the stash.
- Headless: one-shot with no controlling terminal — the tool result is
  the no-human error, the run continues to completion and exits 0.
- A bare Enter returns the declined sentinel; an oversize question
  names the bound; a task child scripted to call ask_user gets the
  refusal result and still completes.
- `--no-ask` strips the tool from the request body's tools array and
  the one-shot notice carries no ask_user mention; `/ask` toggles it —
  three scripted rounds with the tool present, absent, present again,
  the /force toggle tests as the pattern — and `ai tui --no-ask`
  forwards to the backend argv.
- TUI: a tmux capture run asserting "[AI asks]" lands in the thoughts
  pane and "[answer]: " engages the input line, strip the pane border
  characters before matching — the existing tmux cleanup pattern is
  test_agent.py:120-131.

Refer to: TODO/add-subagents.md for the approval-routing analysis this
mirrors, TODO/add-task-notes.md for the
description-teaches-the-affordance pattern, and steering.c:553-605 for
the reader being reused.
