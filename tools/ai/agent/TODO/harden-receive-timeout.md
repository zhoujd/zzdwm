# Harden the receive timeout into a retry

Status: done (2026-12-15) — the classifier change below landed as
designed, with the tests pinned in test_agent.py and test_jobs.py.

## Observation

Two supervised one-shot runs in two days died with `error: receive
response: Operation timed out` (exit 124, EXIT_TIMEOUT) — a ~3-hour
run mid-suite, then a resume round one model turn after launch. The
transcript survived both times and `--continue` resumed cleanly, but
each resume was supervisor surgery: diagnosing, re-issuing the task
tail, re-stating conventions, re-walking what was already done.
add-http-retry.md's 5-attempt backoff covers connection and
HTTP-level failures; a receive-side stall after the request was
accepted still aborted the whole run.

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

## Proposal (as landed)

- At the failure classifier (transport.c:1287-1337): a receive stall
  (`receive_status == -3`) with nothing yet streamed
  (`stream_printed_content == 0`) and not interrupted becomes
  retryable — `*transient = 1`, no `agent_exit_status = EXIT_TIMEOUT`
  on the stall itself — so call_endpoint's existing loop
  (transport.c:1371-1420) re-issues the request under the same
  MAX_HTTP_ATTEMPTS 5 budget (transport.c:36) with the 1<<(n-1)
  backoff capped at MAX_RETRY_AFTER 60 (transport.c:37).
- EXIT_TIMEOUT stays the status when the attempt budget exhausts
  (`!retryable || final_attempt`, transport.c:1317-1319), and
  immediately when content already reached the screen — the
  never-replay-printed-output rule (transport.c:1329-1331) outranks
  this retry exactly as it outranks the EPROTO retry.
- ETIMEDOUT was NOT added to transient_network_error
  (transport.c:1187-1191): connect and send timeouts stay fatal
  (transport.c:1233-1237, 1259-1263) — a dead endpoint should fail
  fast; only a mid-generation silence with nothing shown is the flake
  this retries.
- Output discipline keeps the existing contract (the comment at
  transport.c:1289-1296): a recovered attempt prints only the retry
  notice ("[retrying in Ns (attempt k/5)]"), the `error:` reason line
  waits for the final failed attempt. The stall is a server-side
  silence, so `network_reconnecting` stays clear and the notice says
  retrying, not reconnecting — the existing wording split.

## Residuals, deliberately left

- The stalled generation's server-side tokens are spent either way;
  the retry re-sends the request from the live conversation and pays
  the input tokens again. That is the price of surviving, cheaper
  than a supervisor resume.
- No partial-salvage of the stalled stream (the set-aside roadmap
  item stands on its own).
- The token accounting does not tag retried rounds in [usage]; the
  retry notice in the transcript is the record.

## Tests (as landed)

- `SlowResponse`'s timed-gap event form already stages the
  stall-then-answer shape — headers land, the stream holds silent
  past a tiny AI_TIMEOUT_SECONDS, then the next scripted response
  answers — so no new harness reply type was needed. The split-commit
  duplication of the AgentHarness method block in harness.py (a paste
  error from a0883af, the second copy shadowing the first) was
  removed while there.
- test_agent.py `test_receive_stall_is_retried`: one-shot, stall then
  answer — the run completes, the retry notice appears, no
  `[reconnecting`, the re-sent request is byte-identical, exit 0.
- test_agent.py `test_receive_stall_retries_until_exhausted`: stall
  on every attempt — exit 124, one `error: receive response:` line,
  ordered after the final attempt's notice.
- test_agent.py `test_receive_stall_after_content_is_not_replayed`:
  stall after partial content streamed — immediate 124, no retry
  notice, one request.
- test_agent.py `test_receive_stall_recovery_in_interactive_round`:
  the REPL retries the same way and the conversation continues.
- test_jobs.py `test_one_shot_api_timeout_exit_code` moved from its
  single-accept raw listener to five scripted stalls: the receive
  stall now spends the retry ladder before the 124.

Refer to: add-http-retry.md for the retry loop being extended,
keep-one-shot-alive-after-command-timeout.md for the
EXIT_TIMEOUT-is-deliberate precedent, and the split-tests
transcript (~/.ai/projects/-data-zach-zzdwm/split-tests.jsonl) for
the stall-vs-trickle evidence.
