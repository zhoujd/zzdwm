# Proposal: Native Web Search (`ai search` & Agent `web_search` Tool)

Status: Done by alternate means — shipped as the Lisp plugin `examples/search.l` (`web_search` tool + `/search` command, curl-backed, `AI_SEARCH_URL`/`AI_SEARCH_API_KEY` overrides; `examples/searchmock.py` mocks the reply shape offline). The native-C provider stack in this proposal was never built and its empty checkboxes are intentionally unchecked.

## Goal
Add web search to `ai` as both a standalone subcommand (`ai search`) and a built-in
agent tool (`web_search`), written in plain C, while keeping the single statically
linked musl publish binary (`build.sh -p`) free of dynamic dependencies.

---

## 0. Decision required first: how the request leaves the binary

The current transport is a hand-rolled plain-HTTP/1.1 client over raw sockets;
`AI_API_URL` is required to be an `http://` URL (transport.c rejects anything else).
There is no TLS, no OpenSSL, and no libcurl anywhere in the binary. Every search
provider API (Google CSE, SerpApi, Brave) is HTTPS-only. Two options:

**Option A — route search through the AI proxy (recommended)**
• The proxy already serving `AI_API_URL` (chat completions) gains a search endpoint
  (e.g. `POST /v1/search` with `{query, limit, provider}`); `ai` speaks plain HTTP
  to it exactly as it does for chat.
• `ai` stays TLS-free and roughly the same size; no third-party crypto to audit.
• Provider credentials and provider selection live on the proxy, so `ai` may not
  need `AI_SEARCH_API_KEY` at all — at most a provider passthrough knob.
• Cost: a change outside this repo (proxy side), and search availability becomes
  proxy-dependent. Proxy-side work is out of scope for this checklist.

**Option B — vendor a TLS stack into the binary**
• Vendor mbedTLS (TLS 1.2+1.3, larger) or BearSSL (TLS 1.2 only, ~200 KB) plus an
  embedded Mozilla root bundle (~200 KB), and add `https://` support to transport.c.
• Self-contained: works directly against public APIs with keys in `~/.ai/config`.
• Cost: the ~344 KB publish binary at least doubles; every CVE in the vendored
  stack becomes ours to track; clashes with the hand-rolled-minimal style of this
  codebase. Also the first DNS-dependent path (`getaddrinfo`/`resolv.conf` in
  static musl) — must be verified in scratch/Alpine containers.
• Mocked-HTTP tests must then speak TLS, or sit behind a provider seam.

Everything below (providers, CLI, tool, formatting, tests) is transport-agnostic;
only Phase 1 differs.

## 1. CLI & UX Specification

### Subcommand: `ai search`
```text
Usage: ai search [options] <query>

Options:
  -n, --limit <num>    Number of results (default 5, max 10 — Google CSE page cap)
  --json               Machine-readable output: {title, url, snippet} per result
  --provider <name>    Override the provider for this call (Option A: passthrough)
  -t, --timeout <sec>  Request timeout (overrides AI_TIMEOUT_SECONDS)
```
Dispatch reality: subcommands are matched on `argv[1]` in main.c before flag
parsing and receive the remaining argv (`run_tui (argc - 1, argv + 1)`). `search`
needs its own small option parser; it does not go through the global flag loop
in cli.c. Add it to the "Subcommands:" block of the usage text.
• Human-readable formatter respects `NO_COLOR` (styling is already gated on it).
• Exit codes follow the documented table: 124 for request timeout, 1 for
  API/auth errors, 2 for usage errors.

### Global Flags & Sandboxing
• `--no-web`: strip `web_search` from the agent tools (mirrors `--no-shell`).
• `web_search` stays available under `--no-shell`: it is an in-parent tool like
  `read_file`, not a shell wrapper. The landlock sandbox applies only to exec'd
  children (`run_set_landlock`), so it never touches the search path; under
  Option A (or with embedded roots under B) there is no `/etc/ssl/certs`
  dependency to verify at all.

## 2. Configuration & Environment Variables

Follow the existing `AI_*` conventions in `~/.ai/config`:
• Option A: at most `AI_SEARCH_PROVIDER` (passthrough to the proxy); keys live
  on the proxy.
• Option B: `AI_SEARCH_PROVIDER` (google | serpapi | brave),
  `AI_SEARCH_API_KEY`, and `AI_SEARCH_ENGINE_ID` (Google CSE only).
• config.c keeps a fixed key allowlist (`config_keys[]`, `MAX_CONFIG_KEYS` 16,
  10 in use): new keys must be added there **and** to the `--init-config`
  template, or the config loader will ignore them.
• Prefer a single-credential provider as the default (SerpApi/Brave need one
  key; Google CSE needs key + engine ID). If no default, fail with an error
  naming the missing variable — the two-credential provider is the worst
  first-run failure mode.

## 3. Architecture (C, not Rust/Go)

• `search.h`:
  `struct SearchResult { char title[...]; char url[...]; char snippet[...]; }`
  and `struct SearchProvider { const char *name; int (*search)(const char *query,
  int limit, SearchResult *results, int *count, char *error, size_t error_size); }`.
• `search.c`: shared core — limit clamping, result formatting for both the CLI
  formatter and the tool output, consumed by both frontends.
• `search_google.c` / `search_serpapi.c` / `search_brave.c`: provider adapters
  mapping each API's JSON onto `SearchResult` (cJSON is already vendored).
• Wire-up points: main.c subcommand dispatch; cli.c usage + exit-status text;
  ai.c tool schema JSON (~request.c:163) and handler dispatch table (~dispatch.c:930);
  config.c allowlist + `--init-config` template.

## 4. Implementation TODO Checklist

### Phase 1: Transport (per §0 decision)
• [ ] Option A: extend transport.c with a plain-HTTP POST helper (JSON request
      body, non-streaming response path) for the search endpoint.
• [ ] Option B: vendor the TLS stack + root bundle, add `https://` URL support
      and DNS resolution; verify in scratch/Alpine containers.
• [ ] Define the shared `SearchResult`/`SearchProvider` types and error mapping
      (network/timeout → 124, auth/usage → 1, bad args → 2).

### Phase 2: CLI Subcommand (`ai search`)
• [ ] Add `search` to the main.c subcommand dispatch and its mini option parser.
• [ ] Human-readable formatter (NO_COLOR-aware) and `--json` output.
• [ ] Update usage text and the `--init-config` template.

### Phase 3: Built-in Agent Tool (`web_search`)
• [ ] Register the tool schema (query, limit) in the ai.c schema block and the
      handler in the dispatch table.
• [ ] Add `--no-web` to strip it; keep it available under `--no-shell`.
• [ ] Enforce `AI_TOOL_ROUNDS` and `AI_TIMEOUT_SECONDS` on search calls.
• [ ] Format tool output for LLM context: title, URL, snippet — per-snippet
      truncation ~1 KiB, total well under the 64 KiB tool output cap
      (`MAX_TOOL_LINE` in tool.c).

### Phase 4: Verification & Build
• [ ] Unit tests with mocked JSON responses per provider (loopback HTTP server
      in test/; plain HTTP under Option A, seam-based under Option B).
• [ ] Build the Linux static release (`build.sh -p`); `ldd ./ai` must report
      "not a dynamic executable".
• [ ] Smoke test `./ai search "test"` and `ai -e "search the web for ..."`
      in an isolated container without external OpenSSL libraries.
