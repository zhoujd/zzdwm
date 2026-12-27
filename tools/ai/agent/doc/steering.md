# Steering and Interruption

Steering a running request and interrupting it with ESC.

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
