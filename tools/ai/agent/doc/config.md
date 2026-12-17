# Configuration

Configuration layers, environment keys, and `~/.ai/config`.

Configuration is read from four layers in decreasing precedence:
command-line flags, the environment, `~/.ai/config`, and built-in
defaults. The environment carries the same keys either way:

* `AI_API_URL`: HTTP endpoint or base URL. Default:
  `http://127.0.0.1:8090/v1/chat/completions`.
* `AI_MODEL`: model name. Default: `glm-5.3`; `-m` / `--model`
  overrides it for one run.
* `AI_API_KEY` or `OPENAI_API_KEY`: optional bearer token.
* `AI_TIMEOUT_SECONDS`: API timeout, 1--1800. Default: 300.
* `AI_COMMAND_TIMEOUT_SECONDS`: shell timeout, 1--1800. Default: 600;
  `-t` / `--timeout` overrides it for one run (`0` = unlimited).
* `AI_TOOL_ROUNDS`: maximum consecutive tool/model rounds per user task,
  1--1024. Default: 128.
* `AI_WRAPUP_ROUNDS`: advisory wrap-up notices to the model, 0--1024.
  Reasoning models re-think from scratch every round (reasoning is never
  stored), so a complex task can drift into endless information collection
  until the round limit cuts the model off mid-stride with no answer at
  all. Once a turn crosses this many tool rounds the model gets a user
  message asking it to answer from what it already has, and on the last
  round before the limit it is warned that this response is final — a
  tool call there is wasted, because the conversation stops before its
  result could be read. The wrap-up message names a reading-only stall
  when no `search_replace` has landed yet — endless collecting is the exact
  drift this guard exists for. Default: 16; `0` disables both notices.

  Both limits surface live in the working indicators — the plain-terminal
  heartbeat and the TUI's working border — as
  `AI is working (12s, round 3/128, wrapup 3/16)`: the response in flight,
  1-based within its turn, against the round limit and against the wrap-up
  advisory (capped at `16/16` once past it; the wrapup pair is omitted when
  the advisory is off). A compaction fold runs between the turn's rounds
  and keeps the segments — the counter reads the rounds consumed so far,
  holding there until the turn's next request advances it.
* `AI_THINKING`: `reasoning_effort` sent with every request — `off`, `low`,
  `high`, or `max` — to bound how deeply the model thinks. `off` sends
  `reasoning_effort: none`, asking the model not to think at all, and an
  unset value leaves the depth to the model's adaptive choice — labeled
  `thinking: auto` in the banner. `--think <level>` overrides it for one
  run; the flag and the variable accept the same four levels, matched
  case-insensitively. Default: unset.
* `AI_STREAM`: stream responses token-by-token over SSE instead of buffering
  them. Default: on; set `AI_STREAM=0` to buffer.
* `AI_LANDLOCK`: enforce OS-level workspace rules (Landlock) on approved
  commands under `-C`. Default: on; set `AI_LANDLOCK=0` to rely on the
  lexical path filter alone.

The same keys can live in `~/.ai/config`, one `KEY=VALUE` per line
(quotes optional, `#` comments and blank lines allowed), so a machine
points every `ai` at its endpoint and model without shell-profile
exports; a duplicate key's last line wins. The environment is
per-invocation and outranks the file, and flags outrank both. A missing
`HOME` or an unreadable file is silently ignored — cron, daemons, and
fresh installs behave as before — while an unknown key, a malformed
line, or an oversized value is a startup error naming the key. The file
can hold `AI_API_KEY` in plaintext, so create it mode 600; the agent
warns when it carries the key and is group- or world-readable.
`OPENAI_API_KEY` (a compatibility fallback) and `AI_SUBAGENT` (an
internal parent-to-child marker) are environment-only and never read
from the file. `ai --init-config` writes the file as a fully
commented template of every key with its default — mode 600 inside a
mode 700 `~/.ai`, private by construction — and exits; it refuses to
overwrite an existing file, and because every line is commented the
fresh template changes no behavior. `ai tui --init-config` does the
same before the interface starts, so it needs no terminal.
