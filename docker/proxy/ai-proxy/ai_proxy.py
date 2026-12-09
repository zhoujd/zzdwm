"""Attach the shared API key on an OpenAI-compatible reverse proxy.

Runs with `mitmdump --mode reverse:$AI_UPSTREAM` (see docker-compose.yml).
Clients point at http://127.0.0.1:8090/v1 with no credentials of their
own; the one shared key lives in the .env file next to the compose file.
"""

import os

from mitmproxy import http

_API_KEY = os.environ.get("AI_API_KEY", "").strip()


def request(flow: http.HTTPFlow) -> None:
    """Attach the shared bearer token to every request."""
    if _API_KEY:
        # The proxy owns the credential: a client's own Authorization
        # header, if any, is replaced by the shared key.
        flow.request.headers["Authorization"] = f"Bearer {_API_KEY}"


def responseheaders(flow: http.HTTPFlow) -> None:
    """Stream bodies so SSE chat completions arrive token by token."""
    flow.response.stream = True
