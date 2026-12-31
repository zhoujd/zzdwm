# TUI Exit Forensics

## Problem

The TUI leaves no record of how it died. `tui.c`'s `start_agent`
forks the backend with stdin/stdout pipes and the child's stderr
dup2'd onto the stdout pipe, and the frontend's poll loop simply ends
when `read_agent_output` sets `agent_exited` — the backend's waitpid
status is never decoded, no exit notice is drawn, and nothing is
written anywhere that outlives the pane. `on_signal` covers SIGINT
and SIGTERM only. A monitored run lost frontend, backend, and the
tmux server together mid-suite with no OOM in the kernel log and no
crash output at all: the current design cannot say afterwards whether
the backend segfaulted, was killed, or died in a way the frontend
never observed.

## Goal

1. Decode and report backend death: when the backend exits, reap it
   with waitpid and surface the status — clean exit with its code, or
   the terminating signal — as a notice in the commands pane, instead
   of ending silently on pipe EOF.
2. Leave a persistent cause record: catchable fatal signals in both
   frontend and backend (SIGSEGV, SIGABRT, SIGBUS alongside the
   existing SIGINT/SIGTERM handling) write a one-line cause somewhere
   that outlives the terminal. The state root under `~/.ai` that
   sessions (`~/.ai/projects`) and job logs (`~/.ai/jobs`) already
   occupy is the natural home; the exact path and any size cap are a
   design decision.
3. Cover the uncatchable case: SIGKILL cannot be caught, so a backend
   heartbeat — a touched timestamp while a request or command runs —
   combined with the waitpid decode is what distinguishes "killed"
   from "crashed" after the fact.

## Requirements

- The signal handlers must stay async-signal-safe: the cause line is
  one `write` to a descriptor opened before the signal could arrive,
  never stdio.
- The heartbeat must not add per-round I/O to the request path; the
  one-second border refresh cadence in the frontend loop is the model
  for a cheap tick.
- Pin the visible parts in `test_tui.py`: a backend that dies
  uncleanly produces the exit-status notice, and a clean exit keeps
  today's behavior plus the line. How the test induces an unclean
  backend death under the existing harness is itself a design
  decision — a stub or a self-killing command both fit.
- Update `doc/tui.md` if it describes exit or crash behavior.
- Delete this brief in the landing commit.
