# Proposal: Native Web Search (`./ai search` & Agent `web_search` Tool)

## Goal
Add native Google/web search capabilities to `ai` via both a standalone CLI subcommand (`./ai search`) and a built-in agent tool (`web_search`), while preserving **100% static binary compilation on Linux** (zero external runtime or dynamic `libc`/`libssl` dependencies).

---

## 1. CLI & UX Specification

### Subcommand: `ai search`
Allow users to run quick web lookups directly from the terminal or pipe results into other tools.

```text
Usage: ai search [options] <query>

Options:
  -n, --limit <num>    Number of results to return (default: 5, max: 10)
  --json               Output raw structured JSON (title, url, snippet)
  --provider <name>    Override AI_SEARCH_PROVIDER (google, serpapi, brave)
  -t, --timeout <sec>  Request timeout in seconds (overrides AI_TIMEOUT_SECONDS)
```

### Global Flags & Sandboxing

• --no-web: Disable the web_search agent tool for offline or air-gapped runs (mirrors --no-shell).
• Compatibility with --no-shell: Because web_search is a native built-in tool rather than a shell wrapper, it remains available when --no-shell is active.
• Landlock (AI_LANDLOCK): Verify that workspace filesystem restrictions do not interfere with reading /etc/ssl/certs (or bundle root CAs directly into the binary via webpki-roots / ca-certificates embed).

## 2. Configuration & Environment Variables

Follow existing AI_* conventions in ~/.ai/config and environment variables:
• AI_SEARCH_PROVIDER: Search backend (google | serpapi | brave, default: google).
• AI_SEARCH_API_KEY: API key for the selected search provider.
• AI_SEARCH_ENGINE_ID: Programmable Search Engine ID (cx), required when AI_SEARCH_PROVIDER=google.
(Update ai --init-config template to include commented examples of these variables.)

## 3. Architecture & Static Binary Requirements

To maintain a single, statically linked Linux binary (musl / CGO_ENABLED=0), avoid OpenSSL and headless browsers.
• TLS & HTTP: Use pure static TLS (e.g., rustls in Rust, crypto/tls in Go, or mbedTLS/BearSSL in C/Zig) with embedded Mozilla root certificates so the binary works even on minimal scratch or Alpine containers without /etc/ssl/certs.
• Core Module (src/search/):
	• SearchResult struct: { title: String, url: String, snippet: String }.
	• Provider trait/interface implementing search(query: &str, limit: usize) -> Result<Vec<SearchResult>>.
	• Shared backend logic consumed by both the search CLI subcommand and the web_search LLM tool.

## 4. Implementation TODO Checklist

### Phase 1: Core Search Client

• [ ] Define unified SearchResult schema and error types (map network/API timeouts to exit code 124 and auth/usage errors to 1/2).
• [ ] Implement static HTTPS client with embedded root CA bundle.
• [ ] Implement provider adapters:
	• [ ] Google Custom Search JSON API (https://googleapis.com)
	• [ ] SerpApi (https://serpapi.com) (optional fallback)
	• [ ] Brave Search API (https://brave.com) (optional fallback)
• [ ] Wire up AI_SEARCH_API_KEY, AI_SEARCH_ENGINE_ID, and AI_SEARCH_PROVIDER config loading.

### Phase 2: CLI Subcommand (ai search)

• [ ] Register search subcommand in the CLI argument parser.
• [ ] Implement human-readable terminal formatter (respecting NO_COLOR).
• [ ] Implement --json flag for machine-readable stdout.
• [ ] Update --help output and --init-config template.

### Phase 3: Built-in Agent Tool (web_search)

• [ ] Register web_search tool schema (query, limit) in the model tool registry.
• [ ] Add --no-web flag to strip web_search from available tools.
• [ ] Enforce AI_TOOL_ROUNDS and AI_TIMEOUT_SECONDS limits on search calls.
• [ ] Format tool output cleanly for LLM context consumption (title, URL, snippet, truncated to avoid context bloat).

### Phase 4: Verification & Build

• [ ] Add unit tests with mocked HTTP JSON responses for each provider.
• [ ] Build Linux static release binary (ldd ./ai must report not a dynamic executable or statically linked).
• [ ] Verify ./ai search "test" and ai -e "search the web for..." inside an isolated container without external OpenSSL libraries.
