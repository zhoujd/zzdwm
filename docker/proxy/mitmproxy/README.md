# mitmproxy

## Create the Upgrade Script (upgrade_https.py)

Automatically switches any plain HTTP request from the agent into HTTPS 
before sending it out

```
from mitmproxy import http

def request(flow: http.HTTPFlow) -> None:
    if flow.request.scheme == "http":
        flow.request.scheme = "https"
        if flow.request.port == 80:
            flow.request.port = 443
```

## Create docker-compose.yml

Configure your AI agent to use http://http-proxy:8080 as its proxy and 
make plain http:// requests (e.g., http://openai.com...)

```
services:
  http-proxy:
    image: mitmproxy/mitmproxy:latest
    command: mitmdump -s /scripts/upgrade_https.py --listen-port 8080
    volumes:
      - ./upgrade_https.py:/scripts/upgrade_https.py:ro
    networks:
      - agent-net
    restart: unless-stopped

  ai-agent:
    image: custom-ai-agent:latest
    environment:
      - HTTP_PROXY=http://http-proxy:8080
      - http_proxy=http://http-proxy:8080
      # Point your agent's base URLs to http:// instead of https://
      - OPENAI_BASE_URL=http://openai.com
    depends_on:
      - http-proxy
    networks:
      - agent-net

networks:
  agent-net:
    driver: bridge
```
