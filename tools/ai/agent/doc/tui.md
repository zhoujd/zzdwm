# The TUI

The ncurses TUI: panes, forwarded flags, and the quit pair. The input keys and slash commands it shares with a plain terminal are in [Starting](starting.md) and [Commands and Approvals](commands.md).

Run `tools/ai/agent/ai tui`. It launches the backend in `--ui` mode and
renders three windows: shared AI/user thoughts, AI command status/output, and
a keyboard input box. Pass `-C dir` to the TUI to start in a scoped workspace,
`-f <file>` to preload context into the first prompt, `-l <file>` to evaluate
a Lisp startup file, `-m <name>` to override `AI_MODEL`, `--think <level>` to
override `AI_THINKING` for the run (`off`, `low`, `high`, or `max`, matched
case-insensitively, with `off` sent as `reasoning_effort: none` and any other
value rejected before the first request), and `--quiet` to
fold command output from the start
(`/quiet` toggles it at runtime; `F2` still hides the whole command pane).
Streamed response text paints into the thoughts pane as
the deltas arrive — including the still-incomplete last line — instead of
waiting for each line to finish; decision prompts are the exception, their
fragments held back so a prompt split across a read boundary never paints
raw `[a]llow, [e]dit,` text into a content pane. Two `F1` or `Ctrl+C` presses within two
seconds quit (`C-Q` always does, in one press); the prompt box title names
the gesture and swaps to `F1/C-C again within 2s quits` while a pair is
pending, and any other key starts the pair over — so a mis-hit `F1` beside
`F2`/`F3` costs a hint, not the session. While a request or command runs,
`ESC` interrupts it — the interrupt is reported in the thoughts pane and the
session continues, unlike the `C-C` quit pair. The round-budget ladder's
notices — the auto-steer nudges, the wrap-up grace's entry — land in
the thoughts pane too, so the turn's closing status
stays in the conversation flow instead
of among the tool output below.

A backend death is reported rather than silently taking the session with
it. A backend that exits normally ends the session the way a quit does and
prints `[agent] backend exited with code N` as one plain line after the
screen is restored — above the returning shell prompt, where the scrollback
keeps it after the pane's last frame is gone. A backend killed by a signal
instead paints `[agent] backend ended on signal N` into the commands pane
and leaves the frontend running, the crash frame readable until the user
quits, with the same plain line following the eventual teardown. Either
process dying on a catchable fatal signal appends `frontend pid N died on
signal S` or `backend pid N died on signal S` to `~/.ai/exit-causes.log` —
one async-signal-safe write, so the line exists even when the death happens
mid-draw. And while a request runs the backend restamps
`~/.ai/backend-heartbeat` every three seconds, because an uncatchable
`SIGKILL` leaves no cause line anywhere: a stamp frozen mid-request is the
one trace it leaves.

The layout keys: `F2` maximizes the thoughts pane and `F3` the commands
one; while a pane is maximized, `Tab` swaps the maximization directly to
the other pane — the equal split never appears between the two — and
`F5` restores the split from either side. In the split, `Tab` moves the
`[*]` focus between the two panes. `F6` views the focused pane in a
pager: the pane's rows are dumped to a temporary file as plain text,
the binary re-execs itself as `ai viewer` on that file, and the
built-in viewer takes over the terminal until it quits, after which
the layout repaints. If the executable path cannot be resolved, the
dump falls back to `less`.

The status border carries the working wait, the jobs counts, and the
last landed patch — `Patch (+A -R N file(s))`, joined onto the rest with
the same ` - ` separator the steering notice uses, from the most recent
`[patch applied]` line, counted rather than named so a deep path cannot
crowd the border, and dropped again when an undo reverts it. While `F2`
maximizes the thoughts pane, those facts move to its border.
