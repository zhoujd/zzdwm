from mitmproxy import http

def request(flow: http.HTTPFlow) -> None:
    if flow.request.scheme == "http":
        flow.request.scheme = "https"
        if flow.request.port == 80:
            flow.request.port = 443
