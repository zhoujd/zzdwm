# litellm

## Start & Test with Your ai Agent

```
docker compose up -d

# Point your `ai` CLI at LiteLLM
AI_API_URL="http://127.0.0" \
AI_API_KEY="sk-local-master-key" \
./libexec/ai/ai -m qwen-coder -e "hello"
```
