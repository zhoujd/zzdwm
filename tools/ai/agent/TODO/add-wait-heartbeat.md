# Add a Waiting Heartbeat During AI Requests

Status: the endpoint wait shows nothing until the first content byte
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
- Suite: assert the heartbeat appears on a delayed empty response
  (`run_agent_later` with `delay`), disappears once content streams,
  and leaves no partial line before `[AI request inactive]`.

Compaction note: the same silence surrounds a background
`msg_compact` summarize round; if the heartbeat lives at the endpoint
wait it covers those invisible round-trips for free.
