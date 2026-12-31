# Steering and Interruption

Steering a running request, interrupting it with ESC, and the
round-budget auto-steering the agent runs on its own.

While an AI request or command is running, input is accepted as live steering.
Use one line per steering line and a blank line to queue the completed
direction. Steering typed during a request is sent before the next request;
steering typed during a command is sent with the command result before the next
request. Live steering cannot alter a request already submitted, but it can
guide the next turn. The `[live steering queued]` acknowledgment the terminal
prints for each queued direction is not shown in the TUI, whose `[You]` entry
in the thoughts pane already records the submission.

A line beginning `/btw` is the side-question command, not a direction for the
model: it executes at the break where the steering drains — after tool
execution, between one round and the next, or after the turn's final response
— and the answer prints under `[btw]` without joining the conversation. An
interrupt that stops the command or request ahead of that break takes the
break instead: the line stays steering text and the turn unwinds without the
command. See
[Commands and Approvals](commands.md). Other slash commands still belong to
the `[You]` prompt; typed as live steering, they are steering text.

When the model asks to run a `git commit`, the approval prompt shows what
would land before you answer: a `[staged]:` line, taken from a read-only
`git diff --cached --stat`, renders between the requested command and the
`[a]llow` prompt — `staged: 4 files, +212 / -35` — so approval is not
blind. It is computed only when the command is headed for the human: full
access, trusted first words, and forced steering skip it, and outside a
repository, without git, or with nothing staged the line is absent without
delaying or blocking the prompt.

A lone `ESC` while a request or command runs is the interrupt gesture: the
running turn unwinds with a `[request interrupted]` notice and the session
stays alive at the next prompt, where `Ctrl+C` on a terminal would exit it.
The TUI forwards the byte to the agent behind its pipe, so the gesture works
the same there; at an idle or decision prompt `ESC` does nothing. Arrow and
function keys are escape sequences — their bytes arrive glued to the `ESC`,
which is how the two are told apart — and they pass through as edits, never
as the interrupt.

Steering also runs without you. A reasoning model re-thinks from scratch
every round, so a complex turn can drift into endless information
collection until the round limit cuts it off mid-stride with no answer at
all; the round-budget ladder steers such a turn on its own, in the
harness's voice the steering notices use. A turn in a conversation that
has landed no edits hears three advisory nudges — gentle at an eighth of the budget
(`[auto-steer: gentle nudge sent after N rounds]`), firm at a quarter
(`[auto-steer: firm nudge sent after N rounds]`), final blame at three
eighths (`[auto-steer: final zero-edit warning sent after N rounds]`) —
each riding exactly one request as a pinned block, each asking for
edits while leaving the read-only escape open: an investigative task is
invited to answer directly, never pressed into fabricating changes.
When a task_state plan is active each notice cites it: the open-task
count and the next actionable task, pointing the nudge at the plan's
own pending work instead of a generic exhortation.
The gentle mark is a fixed appointment; the firm and final marks are
ceilings. An ignored nudge is itself information: once a tier has
fired and four more rounds pass with still no edit landed, the next
tier fires early instead of waiting out its scheduled fraction — the
cadence tightens to match the stall it is watching, so a turn that
keeps reading after the gentle nudge meets the firm one well before
the quarter mark.
The final warning splits by mode — an interactive run may use ask_user
or simply stop to check in with the user on how to proceed, while a
one-shot run is told outright not to stop for confirmation and to land
the patch or emit its final report. The
first landed edit — the parent's own, or one landed through a drained
subagent's parting report — silences the ladder for the rest of the
conversation —
the count a later turn reads never resets to zero — and budgets of eight
rounds or less skip them entirely. The ladder never refuses a call and
never strips the tools array, so a legitimate multi-file audit or
refactor runs uninterrupted and the provider's prefix prompt cache
stays warm on the static tools schema. When the budget itself is
reached, the turn enters the wrap-up grace — `[wrap-up grace entered:
N requests left]` — and every remaining request carries a pinned
countdown asking for the final answer; tools stay live through the
grace, and only its last request omits the tools array so the model is
guaranteed to finish in text. The hard stop lands at budget plus grace:
`Stopped after N tool rounds (round budget B, wrap-up G)`. The marks
scale with the budget, so two settings retune everything —
`AI_TOOL_ROUNDS` the width, `AI_WRAPUP_ROUNDS` the grace, clamped to a
quarter of the budget:

| `AI_TOOL_ROUNDS` | `AI_WRAPUP_ROUNDS` | gentle | firm | final blame | wrap-up start | hard stop |
|---|---|---|---|---|---|---|
| 128 (default) | 16 (default) | 16 | 32 | 48 | 128 | 144 |
| 128 | 32 | 16 | 32 | 48 | 128 | 160 |
| 256 | 16 | 32 | 64 | 96 | 256 | 272 |
| 256 | 32 | 32 | 64 | 96 | 256 | 288 |

The gentle column is exact; the firm and final columns are the
scheduled ceilings — an ignored nudge pulls the next tier four
zero-edit rounds after the one before it, never past its ceiling.
At the default budget of 128 that means firm by round 32, or by 20
when the gentle nudge at 16 goes unheeded; final by 48, or by 24.

An editing turn hears nothing until the budget itself, where the grace
takes over — the nudges exist for the zero-edit drift, not for real
work. The ladder is advisory throughout — live steering still lands as
steering, and no tool is ever refused on its say-so. Both settings are
read at startup, so a running session keeps its marks: the `0` value
collapses the grace to the single toolless final request before the
run starts, and `/wrapup [n|off]`
re-points the grace live between prompts ([Commands and
Approvals](commands.md)). The keys' parsing, clamps, and defaults are in
[Configuration](config.md).
