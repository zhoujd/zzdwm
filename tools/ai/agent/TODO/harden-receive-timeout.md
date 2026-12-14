# Harden the receive timeout into a retry

Status: open — design settled 2026-12-14 from two run-killing stalls
(the add-auto-memory run, and the split-tests resume round), with the
transport code read and the evidence in hand.

## Observation

Two supervised one-shot runs in two days died with `error: receive
response: Operation timed out` (exit 124, EXIT_TIMEOUT) — a ~3-hour
run mid-suite, then a resume round one model turn after launch. The
transcript survived both times and `--continue` resumed cleanly, but
each resume was supervisor surgery: diagnosing, re-issuing the task
tail, re-stating conventions, re-walking what was already done.
add-http-retry.md's 5-attempt backoff covers connection and
HTTP-level failures; a receive-side stall after the request was
accepted still aborts the whole run.

The split-tests run also settled the evidence question this brief
originally posed — stalls vs. slow streams are different animals:

- The quiet-period timeout is real: `api_timeout` (default 300s,
  transport.c:757-758) counts silence, not request age, and the
  deadline refreshes as stream chunks arrive. That run's requests
  routinely waited 400-672s alive and well — trickling streams never
  trip it.
- 110 requests, ~295 minutes of endpoint wait, and the only two hard
  silences were the two that killed runs. A stall is a flake, not a
  dead endpoint, and it deserves the retry treatment a refused
  connection already gets.

## Proposal

- At the failure classifier (transport.c:1295-1324): a receive stall
  (`receive_status == -3`) with nothing yet streamed
  (`stream_printed_content == 0`) and not interrupted becomes
  retryable — `*transient = 1`, no `agent_exit_status = EXIT_TIMEOUT`
  on the stall itself — so call_endpoint's existing loop
  (transport.c:1359-1395) re-issues the request under the same
  MAX_HTTP_ATTEMPTS 5 budget (transport.c:36) with the 1<<(n-1)
  backoff capped at MAX_RETRY_AFTER 60 (transport.c:37).
- EXIT_TIMEOUT stays the status when the attempt budget exhausts, and
  immediately when content already reached the screen — the
  never-replay-printed-output rule (transport.c:1321-1323) outranks
  this retry exactly as it outranks the EPROTO retry.
- Do NOT add ETIMEDOUT to transient_network_error
  (transport.c:1187-1191): connect and send timeouts stay fatal
  (transport.c:1233-1237, 1259-1263) — a dead endpoint should fail
  fast; only a mid-generation silence with nothing shown is the flake
  this retries.
- Output discipline keeps the existing contract (the comment at
  transport.c:1292-1294): a recovered attempt prints only the retry
  notice ("[retrying in Ns (attempt k/5)]"), the `error:` reason line
  waits for the final failed attempt. The retry notice path already
  handles both the wait-loop status row and the TUI border wording.

## Residuals, deliberately left

- The stalled generation's server-side tokens are spent either way;
  the retry re-sends the request from the live conversation and pays
  the input tokens again. That is the price of surviving, cheaper
  than a supervisor resume.
- No partial-salvage of the stalled stream (the set-aside roadmap
  item stands on its own).
- The token accounting does not tag retried rounds in [usage]; the
  retry notice in the transcript is the record.

## Tests

- One-shot scripted run against a harness endpoint that accepts the
  request, stays silent past a tiny AI_API_TIMEOUT (1-2s), then
  answers on the second attempt: the run completes, the retry notice
  appears, and the exit is 0 — SlowResponse/Endpoint in
  test/python/harness.py are the pieces to extend for a
  stall-then-answer shape.
- Stall on every attempt: exit 124 with the `error: receive
  response:` line, the reason surfacing only after the final attempt.
- Stall after partial content streamed: immediate EXIT_TIMEOUT, no
  replay — pin the never-replay rule against this new retry.
- Interactive mode: a stall-then-answer round retries the same way
  and the conversation continues.

Refer to: add-http-retry.md for the retry loop being extended,
keep-one-shot-alive-after-command-timeout.md for the
EXIT_TIMEOUT-is-deliberate precedent, and the split-tests
transcript (~/.ai/projects/-data-zach-zzdwm/split-tests.jsonl) for
the stall-vs-trickle evidence.
