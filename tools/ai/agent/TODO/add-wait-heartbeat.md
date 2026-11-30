# Add a Waiting Heartbeat During AI Requests [DONE]

Status: complete and validated. The plain-terminal wait loop prints
`[waiting for the model... Ns]` every 3 seconds, refreshed in place with
`\r` wraps; the first content byte ends it, and it is erased before the
error notices when the request ends without content. The TUI border
reads ` AI is working (Ns) `, counted from `[AI request active]` and
redrawn about once a second. Under `ui_mode` the backend prints nothing
(the TUI owns the display). Tests: heartbeat shows on a slow first
response, is erased after content, and is silent under `--ui` (3 new in
test_agent.py); the TUI border counter has its own tmux test.
arrives. Reasoning models spend that window emitting `reasoning_content`
deltas the scanner discards, so the terminal sits silent for tens of
seconds and it reads as a hang. Two visible gaps, two surfaces:

- Plain-terminal mode: no indicator at all between
  `[AI request active]` and the first streamed text.
- TUI mode: the Commands pane border flips to ` AI is working ` but
  never says for how long, and the thought pane says nothing.

Goal:

- While a request runs and no content has been streamed, print a
  heartbeat line on the plain terminal that refreshes in place, e.g.
  `[waiting for the model... 12s]`, updating every few seconds.
- Stop the heartbeat the moment stream content starts printing (the
  response header takes over), the request finishes, or it is
  interrupted; never leave a stale heartbeat line behind.
- TUI mode gains elapsed seconds, e.g. ` AI is working (12s) `, fed the
  same way; the pane border already redraws on status flips, so this is
  a string change plus a periodic redraw.
- One-shot `-e` runs keep the same behavior: they sit on the same wait
  loop, and a quiet terminal is exactly where the hang impression is
  worst.

Implementation sketch:

- transport.c owns the clock: the threaded wait loop already wakes
  every 100 ms (`transport_call_endpoint_threaded`); count from loop
  entry and consult `transport_stream_printed_content ()` so any
  streamed byte stops the heartbeat.
- Print with a leading `\r` + padding to erase the previous line's
  digits, then `print_line_break ()` discipline so the next real output
  never glues onto the heartbeat; erase the line fully before the
  response header or the next notice prints.
- Honor `terminal_styling` and non-tty stdout the same way other notices
  do: the heartbeat is plain text, no cursor games beyond `\r`.
- TUI: route a new notice line through the existing marker protocol
  (the pane code already matches `[AI request active]` verbatim), or
  keep the border string built from an elapsed counter passed at
  redraw; the border refresh must not steal focus from the input pane.
- The plain-terminal heartbeat must stay silent when the backend runs
  under the TUI (`ui_mode`): the TUI draws its own border counter, and
  heartbeat lines written into the pipe would land in the pane as
  junk. Gate both the print and the erase on `!ui_mode`.
- Suite: assert the heartbeat appears on a delayed empty response
  (`run_agent_later` with `delay`), disappears once content streams,
  and leaves no partial line before `[AI request inactive]`.

Compaction note: the same silence surrounds a background
`msg_compact` summarize round; if the heartbeat lives at the endpoint
wait it covers those invisible round-trips for free.
