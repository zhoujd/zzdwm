# Keep One-Shot Runs Alive After A Command Timeout

Status: done (2026-12-05) — shipped as proposed: the command-timeout
branch in run.c no longer touches `agent_exit_status` (a comment there
records why, and state.h now documents EXIT_TIMEOUT as the API-timeout
status only), the one-shot timeout test asserts the recovery — the
timeout result reaches the next model request, the run finishes on its
scripted response, exit 0 — and the API-retry-failure path still exits
124. Full suite green: 277/277 agent tests plus 16 lisp tests.

Goal:

- A one-shot (`-e`) run treats a foreground command timeout as a tool
  result the model reacts to — retry as a job, split the command,
  whatever — not as a reason for the process to exit. The model that
  timed out a command is the one positioned to recover from it.

Evidence (trusted-commands run, 2026-12-05):

- Round 53, after landing the whole implementation across six clean
  patches and a green build: `[AI requests command]: make test 2>&1 |
  tail -60` → `[command timed out after 600 seconds]` → the process
  exited 124 with no further model round. The final response before
  it was "Build is confirmed green with all implementation landed.
  Now the genuinely unfinished steps: the full test suite, then
  binary/whitespace verification." The timeout message was appended
  to the transcript, but no model ever read it.
- Mechanism: `run.c:255` sets `agent_exit_status = EXIT_TIMEOUT` when
  the command timeout fires; `ai.c:618-619` returns immediately in
  one-shot mode whenever `agent_exit_status != EXIT_SUCCESS`, so the
  recoverable command timeout shares the fatal path reserved for API
  timeouts. `state.h` documents the intent ("EXIT_TIMEOUT after an
  API or command timeout") — but only the API timeout is unrecoverable:
  the command timeout has a designed recovery (start_job is exempt
  from `-t`), and this run is the proof the recovery can never be
  reached in one-shot mode.
- The export run survived its 300s watchdog only by accident: that
  timeout came from the external `timeout` binary's exit status (a
  completed command), not the agent's own `-t` mechanism. The first
  monitored run to hit the agent's own timeout in `-e` mode died.

## Proposals

1. Drop `agent_exit_status = EXIT_TIMEOUT` from the command-timeout
   branch (run.c:255): a command timeout is a normal, recoverable
   tool outcome. Keep EXIT_TIMEOUT for the transport path — five
   failed API attempts really is fatal — so ai.c:618-619 keeps its
   meaning there. The process exit code on a command-timeout run
   becomes whatever the run actually ends with (0 after a clean
   finish, EXIT_CANCELLED after SIGINT).
2. Tests: a one-shot run whose first command sleeps past a tiny `-t`
   still reaches its second scripted response (the model saw the
   timeout result and continued) and exits 0; the interactive path is
   unchanged (the timeout line still prints); the API-retry-failure
   path still exits EXIT_TIMEOUT.

## Non-goals

- Changing the timeout's escalation behavior (SIGCONT/SIGTERM/grace
  SIGKILL) or `-t` defaults — only who gets told about it.
- Jobs: `start_job` is already exempt from `-t` and stays so.
