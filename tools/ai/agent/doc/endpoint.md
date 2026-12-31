# Endpoints

Endpoint transport, retries, streaming, and token usage.

Endpoints are plain HTTP over IPv4; `AI_API_URL` hosts may be dotted quads or
hostnames (resolved per request with `getaddrinfo`, first IPv4 address wins).
HTTPS would require a TLS implementation and violate the zero-runtime-dependency
design; use a local gateway or a trusted loopback proxy when encryption is
required.

Transient endpoint failures are retried automatically, in interactive and
one-shot mode alike: HTTP 429 and 5xx responses, and connections that are
refused or reset mid-request, are retried up to 5 attempts with exponential
backoff (1s, 2s, 4s, 8s), honoring an integer `Retry-After` header when the
endpoint supplies one (capped at 60s). A stream that ends without any
content counts as transient too — recovered attempts show only the retry
notice, and the reason line surfaces once if every attempt fails. Other
4xx responses are never retried —
a retry cannot fix a protocol or request error — and a failed attempt mutates
nothing, so the conversation stays intact. Each retry prints
`[retrying in Ns (attempt N/5)]` so the stall stays visible — `[reconnecting
in Ns (attempt N/5)]` when the failure is the network itself, and while the
endpoint stays down the wait heartbeat says
`[AI is reconnecting (Ns, round 3/128, wrapup 3/16 n1, patch 2)]` (the
TUI border: `AI is reconnecting (Ns, ...)`) instead of waiting on the model,
flipping back once a connection lands. A stream whose
tokens already reached the screen is never replayed: once any output is
visible, the attempt is final.

Responses stream token-by-token when the endpoint answers with
`text/event-stream`: the request asks for `stream`, content deltas print
under `[AI Response]:` as they arrive, and the first text appears in about one
round-trip instead of after the whole reply buffers. Deltas are reassembled
into the same message the buffered path parses, so tool calls, session logs,
and conversation state are byte-identical; keep-alive comments, `event:` and
`id:` fields are ignored, and a plain JSON reply (streaming declined) falls
back to buffering automatically. Raw stream bytes are scanned and discarded,
never stored: reasoning models can emit megabytes of reasoning deltas before
their first answer token, and only the answer text, tool calls, and usage
counters are kept, so a long stream cannot exhaust the receive buffer. The
API timeout acts as a per-quiet-period limit while streaming — every received
chunk resets it.

The request body faces the mirror rule on the way out: the endpoint decodes
it as strict UTF-8 and rejects an undecodable body outright, so every byte
embedded in a message is validated as it is encoded. Valid UTF-8 passes
through untouched, and a byte that cannot decode — a Latin-1 file read by
`read_file`, binary command output, a pipe in another encoding — is quoted
as `\xNN`, the same notation the display and patch errors use, so the model
sees which byte was there instead of a silent replacement. A byte-offset
tail cut that would split one multi-byte character steps to the next
character first, and a session saved before this rule existed has its
stored lines quoted the same way on `--resume`/`--continue`, so an old
transcript cannot replay the failure.

Token usage is reported from the endpoint's `usage` object. The interactive
agent prints one line at exit, and one-shot mode prints it after each round:
`[usage] tokens: 12.4k in / 3.1k out, 7 rounds, context 3.2k` — cumulative
billed prompt and completion tokens summed per round, the model round count,
and the latest request's context size, so prompt growth and the
`MAX_MESSAGES` drop-oldest pruning become visible. Totals accumulate across
`/new` and are omitted when no round succeeded.
