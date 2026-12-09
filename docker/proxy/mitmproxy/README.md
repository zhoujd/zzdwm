# mitmproxy

## Create the Upgrade Script (upgrade_https.py)

Automatically switches any plain HTTP request from the agent into HTTPS 
before sending it out

## Create docker-compose.yml

Configure your AI agent to use http://http-proxy:8080 as its proxy and 
make plain http:// requests (e.g., http://openai.com...)
