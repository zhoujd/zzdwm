# Configuration

Configuration layers, environment keys, and `~/.ai/settings.json`.

Configuration is read from four layers in decreasing precedence:
command-line flags, the environment, `~/.ai/settings.json`, and
built-in defaults. The environment carries the same keys either way:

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
* `AI_WRAPUP_ROUNDS`: the wrap-up grace's length in requests past
  `AI_TOOL_ROUNDS`, 0--1024, clamped to a quarter of the budget so a
  small budget's runway stays proportional, never fewer than one.
  Reasoning models re-think from scratch
  every round (reasoning is never stored), so a complex task can drift
  into endless information collection until the round limit cuts the
  model off mid-stride with no answer at all. A turn with zero edits
  landed now escalates on its own: three advisory nudges at an eighth,
  a quarter, and three eighths of the budget ask the model to start
  landing edits — each wording leaves the read-only escape open — and
  the first landed edit silences the rest. When the budget itself is
  reached the turn enters the grace: every remaining request carries a
  pinned countdown asking for the final answer, tools stay live
  through the grace, and only its last request omits the tools array
  so the model must finish in text. The ladder never refuses a tool
  before that final request: every other request keeps the full set,
  so the provider's prefix prompt cache stays warm on the static tools
  schema. The ladder's marks per setting pair are tabulated in
  [Steering and Interruption](steering.md). Set to `0` the grace
  collapses to the single toolless final request: the budget is
  followed by exactly one last request, then the hard stop. Default:
  16.

  Both limits surface live in the working indicators — the plain-terminal
  heartbeat and the TUI's working border — as
  `AI is working (12s, round 3/128, patch 2)`, gaining the wrap-up pair
  past the budget (`round 129/144, wrapup 1/16 n1, patch 2`): the response
  in flight, 1-based within its turn, against the round limit — the
  budget extended by the grace once it starts; the wrap-up pair counts
  the grace requests consumed, 1 on the grace's first request through
  the length on its toolless final one, and only appears once the turn
  is past its budget; the patch
  count is the conversation's landed edits — `search_replace` and
  `write_file` alike, plus the landed edits a drained subagent reports,
  carried across turns so a follow-up prompt never
  calls a landed file zero. A compaction fold runs between the turn's
  rounds and keeps the segments — the counter reads the rounds
  consumed so far, holding there until the turn's next request
  advances it.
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
* `AI_PAGER`: hand the file to this command instead of the built-in
  pager when `ai viewer` pages ([The Viewer](viewer.md)). Default:
  unset; an empty value is the neutral form, leaving the built-in
  pager in place.
* `AI_SEARCH_ENGINE`: `external` hands the `grep` and `find_files`
  tools — and their `ai grep` and `ai find` command-line forms — to
  the installed `rg` and `fd` binaries for native speed —
  forked and execed directly, never a shell, with the same interface
  and a silent fall back to the built-in walker when anything about
  the engine misbehaves (see [Find](find.md)). Any other
  value, including unset, keeps the dependency-free in-process walk.
  Default: unset.

The same keys can live in `~/.ai/settings.json` — a JSON object whose
`env` object holds the twelve environment names above with string values
that parse exactly the same way — so a machine points every `ai` at
its endpoint and model without shell-profile exports; a duplicate key
keeps its last one, and an empty `env` object is the neutral file that
leaves every setting to the environment and the defaults. The
environment is per-invocation and outranks the file, and flags outrank
both. A `permissions` object holds `additionalDirectories`: an array
of path strings, each granted read-write outside the `-C` workspace
for the run (see doc/workspace.md); `~` alone or an `~/` prefix
expands against `$HOME`, any other spelling stays literal. A missing
`HOME` or an absent file is silently ignored — cron, daemons, and
fresh installs behave as before — while anything else is a startup
error naming the key or member: malformed JSON, an unknown key at
either level, an unknown `permissions` member, a non-string value, a
non-object `env`, a non-array `additionalDirectories`, or an oversized
value or file. A known environment key sitting at the top level — the
flat layout an earlier scaffold wrote — is refused with a hint to
move it under `env`, so an old file surfaces on the next run instead
of lingering. An `additionalDirectories` entry that fails to resolve
at startup is the same hard exit, described in doc/workspace.md. The
file can hold `AI_API_KEY` in plaintext, so create it mode 600; the
agent warns when it carries a non-empty key and is group- or
world-readable. `OPENAI_API_KEY` (a compatibility fallback) and
`AI_SUBAGENT` (an internal parent-to-child marker) are environment-only
and never read from the file.

`ai --init-config` writes `~/.ai/settings.json` as a template — every
key with its built-in default value inside `env`, and an empty
`permissions.additionalDirectories`, mode 600 inside a mode 700
`~/.ai`, private by construction — and exits; it refuses to overwrite
an existing file, and because every default value is the built-in
default the fresh template changes no behavior. `ai tui
--init-config` does the same before the interface starts, so it needs
no terminal.
