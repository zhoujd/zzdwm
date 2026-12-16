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

A lone `ESC` while a request or command runs is the interrupt gesture: the
running turn unwinds with a `[request interrupted]` notice and the session
stays alive at the next prompt, where `Ctrl+C` on a terminal would exit it.
The TUI forwards the byte to the agent behind its pipe, so the gesture works
the same there; at an idle or decision prompt `ESC` does nothing. Arrow and
function keys are escape sequences — their bytes arrive glued to the `ESC`,
which is how the two are told apart — and they pass through as edits, never
as the interrupt.
