# Add --think <level> to the ai CLI (backend and tui)

Status: done — implemented by the supervised ai session:
cli_thinking_level (cli.c) owns the value set so the flag and
AI_THINKING agree (off maps to "none"; any other value exits 2 before
the first request); the flag overrides environment and config; the TUI
forwards its argument verbatim and unvalidated. Tests:
test_tui_think_flag_is_forwarded, test_think_flag_supplies_effort,
test_think_flag_wins_over_environment,
test_think_flag_rejects_invalid_values,
test_thinking_effort_environment_is_case_insensitive,
test_think_flag_wins_over_config_file,
test_think_flag_off_maps_to_none. The full suite ran green at 296.
This file is the task brief as pinned for that session, moved from
.ai/think-brief.md after completion.

Task from the maintainer, verbatim:

- Flag signature: `--think <level>`. No short form: `-t` is already
  `-t, --timeout <sec>` in both usage texts.
- Accepted values: off, low, high, max (case-insensitive).

## Settled facts — do not re-derive, do not re-probe

- The wire field is `reasoning_effort` (ai.c build_request).
  The live endpoint rejects the literal string "off" (HTTP 400,
  error code 1210) and its legal set is none, minimal, low, medium,
  high, xhigh, max. `none` was probed and works (200, no reasoning
  content in the reply).
- Therefore `--think off` MUST be sent as `"none"`: map off -> none
  exactly once, at validation time, and store the canonical value.
  low/high/max pass through unchanged. This is the only mapping; do
  not add others (minimal/medium/xhigh stay rejected by the CLI).
- The endpoint is case-sensitive ("NONE" returns 400), so every
  accepted value is lowercased before it is stored or sent.
- Precedence: the flag overrides AI_THINKING for this run only,
  exactly like `-m` overrides AI_MODEL and `-t` overrides
  AI_TIMEOUT_SECONDS (ai.c). The env/config value applies
  only when no flag was given. Nothing is persisted.
- Invalid or missing value: usage error -> exit code 2 (see the
  usage "Exit status" block), message in the style of the AI_THINKING
  error at ai.c.
- AI_THINKING env/config gains the same value set (off/low/high/max,
  case-insensitive, off -> none) so the flag and env agree; update its
  error message to name all four values.

## Touch points

Backend (`./ai`):

- cli.c: usage text, a parse_*_flag helper modeled on
  parse_cwd_flag or parse_timeout_flag, the flag
  dispatch chain, and a getter like cli_timeout_override().
- ai.c: static `thinking_effort[8]` — its comment says
  "always think, so there is no off position", which becomes false:
  rewrite it. Env validation; CLI-over-env precedence; request
  injection; the banner "thinking: %s"/"auto" strings.

TUI (`./ai tui`):

- main.c strips the "tui" token (main.c) so remaining flags
  reach tui_main. tui.c has its OWN usage and
  parse_arguments: add the flag there too, stored like
  `model_override` (static const char *).
- The TUI forks the backend and forwards overrides in the execv
  argument array (tui.c; -m and -t). Forward
  `--think <level>` the same way, verbatim and unvalidated — the
  backend is the single validation site, same policy as the other
  forwarded flags.

Docs:

- tools/ai/agent/README.md: document the flag wherever -m/-t are
  documented, and update any AI_THINKING value list.

Tests (test/test_agent.py, 282 tests, must stay green):

- Parsing: `--think low|high|max|off` and case variants reach the
  request body's `reasoning_effort` field, with off -> "none".
  run_agent already injects `-t <flag>` (test_agent.py); extend
  that or build commands directly.
- Precedence: AI_THINKING set in the environment + --think given ->
  the flag wins; AI_THINKING alone still applies.
- Invalid values (e.g. `--think medium`, `--think sideways`) and a
  missing value (`--think` as the last argument) -> exit 2 with a
  usage-style error on stderr. Model on the invalid-timeout suite at
  test_agent.py.
- Banner: shows the effective value (and "auto" when unset stays).
- TUI: the suite drives the real TUI in tmux (test_agent.py
  passes `tui -t 17`); add a tui-side case for --think forwarding if
  that harness can observe it, otherwise cover tui parse_arguments
  the way existing tui tests do. Skip only if genuinely unharnessable,
  and say so in the final report.

## Conventions

- C11, -Werror, zero dependencies, embedded JSON. Match the existing
  brace style and comment voice.
- Never print or write the API key, endpoint credentials, or live
  session output into repository files.
- DO NOT commit, tag, or run build.sh -p. Leave all changes in the
  working tree for review.
- Build and run the full suite until green:
  `make -C tools/ai/agent test`

## Read first (once, surgically)

- tools/ai/agent/cli.c — usage, parse helpers, dispatch, getters
- tools/ai/agent/ai.c
- tools/ai/agent/tui.c
- tools/ai/agent/main.c — whole file, it is short
- test/test_agent.py
- tools/ai/agent/README.md options section

## Done when

- `./ai --think <v>` and `./ai tui --think <v>` both accept
  off/low/high/max in any case; `--think off` sends
  `reasoning_effort: "none"`; invalid input exits 2 from both entry
  points; the flag beats AI_THINKING; both usage texts and the README
  document the flag; `make -C tools/ai/agent test` is green.
