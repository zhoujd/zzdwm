# ai

`ai` is a compact, static Linux agent for OpenAI-compatible chat
completion endpoints. It keeps a multi-turn conversation, exposes a shell
tool, file tools, a structured task-state tool, and a question channel
(`ask_user`) to the model, and keeps a human at every command boundary.

## Quick Start

Build the release agent and optional ncurses TUI:

```sh
make -C tools/ai/agent ai
```

Run it interactively with `tools/ai/agent/ai`, or make a single request:

```sh
tools/ai/agent/ai -exec "summarize this repository"
```

The manual lives in [doc/ai.md](doc/ai.md): one page per topic, from
building and running through tools, sessions, configuration, endpoints,
skills, and Lisp plugins.

## License

GPL-3.0 or later — see `LICENSE`. The license covers everything under
`tools/ai/agent` and the publish build shipped as `libexec/ai/ai`,
except `cJSON.c` and `cJSON.h`, which are vendored from MIT-licensed
cJSON (Dave Gamble and contributors) and keep their own notice.

Every source, test, script, and example file carries an
`SPDX-License-Identifier: GPL-3.0-or-later` tag; the two vendored
cJSON files keep their MIT notice in place.
