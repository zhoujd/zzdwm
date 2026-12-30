# Steering and Interruption

Steering a running request, interrupting it with ESC, and the wrap-up
ladder the agent runs on its own.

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
harness's voice the steering notices use. A turn with zero edits landed
hears an advisory stall nudge at an eighth of the budget — `[stall nudge
sent after N rounds]` — and at a quarter the wrap-up window opens early
as a rescue gate, `[wrap-up window entered early at round N]`: the
exploration tools (grep, find_files, list_dir, and the background job and
task spawns) are refused until the first edit lands, while read_file, the
edit tools, and the shell still answer — a terminal-side `rg` stays open,
but only an edit-tool patch lifts the window, whole: `[wrap-up window
lifted: edit landed]`, the full budget restored. A rescue window that
never sees an edit ends the turn in text at its stop — `Stopped after N
tool rounds; the wrap-up window closed with zero edits landed`. A turn
that has landed edits hears nothing until the budget's own tail window,
the last wrap-up requests, which inverts the gate: edits and shell are
refused (read-only tools, `ask_user`, lisp, and memory still answer) and
the final request carries no tools at all. The marks scale with the
budget, so two settings retune everything — `AI_TOOL_ROUNDS` the width,
`AI_WRAPUP_ROUNDS` the depth, the window clamped to a quarter of the
budget:

| `AI_TOOL_ROUNDS` | `AI_WRAPUP_ROUNDS` | stall nudge | early entry | zero-edit stop |
|---|---|---|---|---|
| 128 (default) | 16 (default) | 16 | 32 | 48 |
| 128 | 32 | 16 | 32 | 64 |
| 256 | 16 | 32 | 64 | 80 |
| 256 | 32 | 32 | 64 | 96 |

An editing turn has no early marks at all: it runs to the budget itself,
its tail window the last wrap-up requests. The ladder is advisory
throughout — live steering still lands as steering, and every refusal
explains itself in the tool result the model reads. Both settings are
read at startup, so a running session keeps its marks: the `0` value
switches the whole ladder off before the run starts, and `/wrapup [n|off]`
re-points the window live between prompts ([Commands and
Approvals](commands.md)). The keys' parsing, clamps, and defaults are in
[Configuration](config.md).
