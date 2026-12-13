# litellm

A LiteLLM proxy fronting this repo's local engines plus one cloud
model behind a single OpenAI-compatible endpoint — the interface the
`ai` agent already speaks.

## Start

```sh
docker compose up -d
docker logs -f litellm   # watch the config load and models register
```

| model_name | engine | backend address |
|---|---|---|
| `qwen-coder` | Ollama `qwen2.5-coder:7b` | `127.0.0.1:11434` |
| `qwen-vllm` | vLLM `Qwen/Qwen2.5-Coder-7B-Instruct` | `127.0.0.1:11434/v1` |
| `gemini-flash` | Gemini cloud, key from the environment | — |
| `glm-5.3` | the lab endpoint the ai agent itself defaults to | `10.11.70.11:8090/v1` |

Both local stacks claim host port 11434 (the vllm compose maps vLLM's
8000 onto "Ollama's old port"), so the two engines alternate — run one
at a time; the model whose engine is down fails its calls. Bring your
own keys in the shell: `GEMINI_API_KEY` for gemini-flash, `AI_API_KEY`
for glm-5.3 — both optional, and a model without its key fails per
call, which its fallback to `qwen-coder` catches. The proxy
itself binds loopback only (`--host 127.0.0.1` in the compose command):
host networking exists to reach the engines on the host's `127.0.0.1`,
not to expose the proxy to the LAN. The master key is a local
placeholder — change it before anything real rides this.

## Point the ai agent at it

One run, inline:

```sh
AI_API_URL="http://127.0.0.1:4000/v1/chat/completions" \
AI_API_KEY="sk-local-master-key" \
./libexec/ai/ai -m qwen-coder -e "hello"
```

Persistent, for every run: write `AI_API_URL` and `AI_API_KEY` into
`~/.ai/config` (`ai --init-config` writes the commented, mode-600
template) and set `AI_MODEL=qwen-coder` there too, or keep passing
`-m` per run. With `AI_MODEL=glm-5.3` the agent rides the same lab
backend its default `~/.ai/config` points at, one proxy hop deeper:
ai → litellm (4000) → `10.11.70.11:8090`.

Retry layers stack: the ai agent retries 429/5xx five times with
backoff, and LiteLLM's `num_retries: 2` retries again underneath —
worst-case latency multiplies, so raise neither casually.
