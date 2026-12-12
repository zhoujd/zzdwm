#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Mock servers for testing examples/search.l without network or keys.

Usage:
    searchmock.py engine   # port 8123: GET /search?q=... -> Brave reply shape
    searchmock.py model    # port 8124: two-turn /v1/chat/completions; the
                           # first reply issues a web_search tool call, the
                           # second logs the tool result it received

The engine echoes the query into each result's title, so the run proves
the query actually reached the server URL-encoded. The model logs each
request to stderr, so the caller can read the schema it was given and
the tool result that rode back.
"""
import json
import sys
import urllib.parse
from http.server import HTTPServer, BaseHTTPRequestHandler


class EngineHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        query = urllib.parse.parse_qs(
            urllib.parse.urlparse(self.path).query).get("q", [""])[0]
        body = json.dumps({"web": {"results": [
            {"title": f"Result one for {query}", "url": "https://example.com/one",
             "description": "first mock result"},
            {"title": f"Result two for {query}", "url": "https://example.com/two",
             "description": "second mock result"},
        ]}}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


class ModelHandler(BaseHTTPRequestHandler):
    state = {"request": 0}

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        request = json.loads(self.rfile.read(length) or b"{}")
        self.state["request"] += 1
        if self.state["request"] == 1:
            names = [tool["function"]["name"] for tool in request.get("tools", [])]
            print("request 1 tools:", names, file=sys.stderr)
            message = {
                "role": "assistant", "content": None,
                "tool_calls": [{
                    "type": "function", "id": "call-1",
                    "function": {"name": "web_search",
                                 "arguments": json.dumps({"query": "rust async"})},
                }],
            }
        else:
            for entry in request.get("messages", []):
                if entry.get("role") == "tool":
                    print("tool result:", repr(entry["content"]), file=sys.stderr)
            message = {"role": "assistant",
                       "content": "searched; both mock results retrieved"}
        body = json.dumps(
            {"choices": [{"message": message, "finish_reason": "stop"}]}
        ).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


ROLES = {
    "engine": (8123, EngineHandler),
    "model": (8124, ModelHandler),
}


def main():
    if len(sys.argv) != 2 or sys.argv[1] not in ROLES:
        sys.exit(__doc__)
    role, handler = ROLES[sys.argv[1]]
    HTTPServer(("127.0.0.1", role), handler).serve_forever()


if __name__ == "__main__":
    main()
