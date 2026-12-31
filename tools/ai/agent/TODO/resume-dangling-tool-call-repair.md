# Resume Repair for Dangling Tool Calls

## Problem

A session whose run died mid-round — a TUI death, a kill, a crash —
leaves the transcript ending in an assistant message with
`tool_calls` and no tool results after it. `msg.c`'s session replay
restores messages verbatim and `request.c`'s builder concatenates
them verbatim, so a `--continue` round sends the dangling shape to
the endpoint as-is. The local endpoint happens to accept an
assistant tool_calls message followed by a user message, which is why
a crashed session resumed cleanly in a monitored run; a strict
OpenAI-protocol endpoint rejects that shape with HTTP 400, and there
every mid-round death makes the session permanently unsteerable —
exactly the sessions that most need a `--continue` recovery round.

## Goal

Repair the tail at replay: when the restored window ends with an
assistant tool_calls message whose calls carry no tool results after
it, synthesize one tool result per unanswered call — the
`toolcall_append_result` JSON shape from `toolcall.c`: role tool, the
call's own id and name, and a content saying the run ended before the
result arrived so the state is unknown — so the messages array is
endpoint-legal before the steering user message appends. The ids and
names ride in the dangling message's stored JSON; parse them from
there.

## Requirements

- Repair only trailing dangling calls. A mid-window orphan cannot
  occur today — `oldest_drop_range` drops an assistant tool call
  together with its replies — and synthesizing mid-window results
  would invent history the window does not hold.
- Make the repair visible: a `[session]` notice line at resume saying
  the transcript ended mid-round and how many calls were answered
  with placeholders, so a human resuming knows what the model will
  see.
- Pin it from both ends: in `test_session.py` (a hand-written
  transcript ending in unanswered tool_calls, resumed, restores a
  window whose tail pairs every call) and in `test_agent.py` (the
  resumed run's first request carries a tool result for every
  tool_call_id and the endpoint harness accepts the shape). The
  existing torn-line and tool-round-trip tests in `test_session.py`
  are the neighboring patterns.
- Document the repair in `doc/sessions.md` where `--continue` is
  described.
- Delete this brief in the landing commit.
