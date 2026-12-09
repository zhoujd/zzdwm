# ai proxy

# Reverse Proxy to an External AI API (e.g., OpenAI, Anthropic, Ollama)

```
services:
  ai-proxy:
    image: mitmproxy/mitmproxy:latest
    network_mode: host
    command: >
      mitmdump
      --mode reverse:https://openai.com
      --listen-host 192.168.56.100
      --listen-port 8090
    volumes:
      - ./mitmproxy-certs:/root/.mitmproxy
    restart: unless-stopped
```

## Forward Proxy Mode (If the agent uses 192.168.56.100:8090 as an HTTPS Proxy)

```
services:
  http-proxy:
    image: mitmproxy/mitmproxy:latest
    network_mode: host
    command: >
      mitmdump
      -s /scripts/upgrade_https.py
      --listen-host 192.168.56.100
      --listen-port 8090
    volumes:
      - ./upgrade_https.py:/scripts/upgrade_https.py:ro
      - ./mitmproxy-certs:/root/.mitmproxy
    restart: unless-stopped
```
