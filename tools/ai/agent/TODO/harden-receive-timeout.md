# Harden the receive timeout into a retry

Status: open — seeded 2026-12-14 from the supervised add-auto-memory
run, not yet design-settled.

## Observation

A ~3-hour supervised one-shot run died with `error: receive response:
Operation timed out` (exit 124, EXIT_TIMEOUT) while waiting on a long
model generation — one stalled receive, whole run gone. The transcript
survived and `--continue` resumed cleanly, but the resume was
supervisor work: re-issuing the task tail, re-stating conventions,
re-walking what was already done. add-http-retry.md's 5-attempt
backoff covers connection and HTTP-level failures; a receive-side
stall mid-generation is a different failure that still aborts.

## Shape to settle

- Distinguish a connect/HTTP failure (already retried) from a receive
  stall after the request was accepted: the latter has spent tokens
  and has a half-built response the transport may or may not hold.
- A bounded retry of the request (once? the AI_HTTP_RETRY count?) on
  receive timeout, with the partial response discarded and the round
  re-issued, versus the current clean abort.
- The keep-one-shot-alive-after-command-timeout.md precedent: EXIT_TIMEOUT
  stays a deliberate status for genuinely dead endpoints; the question
  is whether one receive stall deserves it.
- Evidence to gather: how often the endpoint stalls vs. dies, and what
  the resumed session's token cost was versus a re-issued request.

Refer to: add-http-retry.md for the retry machinery already in
transport.c, and keep-one-shot-alive-after-command-timeout.md for the
run-survives-a-tool-failure shape this would extend from commands to
the model channel.
