# ai-proxy

Local authenticated reverse proxy for OpenAI-compatible AI endpoints.

It listens on `127.0.0.1:8090`, forwards every request to `AI_UPSTREAM`,
and replaces the client's credentials with the shared key from `.env`.
Point clients at the proxy with any placeholder key:

    AI_API_URL=http://127.0.0.1:8090/v1
    AI_API_KEY=proxy

## Setup

    cp .env.example .env
    $EDITOR .env      # set AI_API_KEY; adjust AI_UPSTREAM if needed
    docker compose up -d

`.env` is git-ignored (repo root .gitignore); `.env.example` documents
the variables. The upstream's real key never appears in client
configs or shell history.

`AI_UPSTREAM` may be `http://` or `https://`; mitmproxy's reverse mode
speaks TLS to the upstream either way. If the upstream's certificate is
self-signed, set `AI_SSL_INSECURE=1` in `.env` to skip verification.

Clients may likewise use either scheme for the proxy address: mitmproxy
auto-detects TLS on the listener and terminates it, so
`https://127.0.0.1:8090/v1` works against http and https upstreams
alike (a plain-IP https proxy address will be self-signed — trust the
persisted CA or skip client verification). The CA certificate lives in
the `mitmproxy-certs` volume and survives restarts:

    docker run --rm -v ai-proxy_mitmproxy-certs:/c:ro alpine \
        cat /c/mitmproxy-ca-cert.pem > mitmproxy-ca-cert.pem

## Verify

    curl -s http://127.0.0.1:8090/v1/models -H 'Authorization: Bearer test' | head

With a valid `AI_API_KEY` this returns the model list; without one the
upstream answers 401, which still proves the forwarding path works.

## Where it is used

- `tools/ai/agent` sample config: `AI_API_URL=http://127.0.0.1:8090/v1/chat/completions`
- `tools/ai/python/ai.py`: `AI_API_URL=http://127.0.0.1:8090/v1`
- Any OpenAI-compatible client; paths after `/v1` pass through unchanged.

Streaming (SSE) responses are relayed incrementally, so token streaming
works as if talking to the upstream directly. For a plain intercepting
HTTP(S) proxy with TLS cert trust, use `docker/proxy/mitmproxy` instead.
