# Proposal: Lisp-Defined Agent Tools (`ai-define-tool`)

Status: done — implemented across lisp.c/toolcall.c/ai.c/run.c/cli.c
(+683/-30 over 10 files, ~440 of them C); Phase 4 pinned by 24 tests in
test/test_lisp.py; `build.sh -p` static, 509392 bytes. Close-out notes in
§7.

## Goal
Let `.agents/lisp` / `~/.ai/lisp` plugins register model-visible tools beside
the human slash commands they define today: the Emacs shape, where one `defun`
serves the human (`/name`) and the model (tool schema) alike. A per-project
tool kit then exists without recompiling the binary.

## 0. Decision required first: the trust tier of a model-invoked handler

Lisp code gains a third evaluation context. Today: load-time (auto-discovered
plugin code, safe hosts only) and human-invoked (a typed `/command` handler or
a `--load` file, everything unlocked — lisp.c:45-57). The new one is
model-invoked: the agent's tool loop evaluates a plugin handler because the
model called its tool.

| host | load-time | human-invoked | model-invoked |
|---|---|---|---|
| ai-read-file, ai-list-dir, ai-getenv, ai-print | yes | yes | yes |
| ai-run | refused | approval gate | approval gate (same prompt the model's own shell tool gets) |
| ai-send | refused | yes | **refused** |
| ai-complete | refused | yes | **refused** |

• ai-send stays human-only: it injects text tagged as human-requested output;
  a model-invoked path would let a tool handler forge that provenance.
• ai-complete stays human-only: model-triggering-model with no bound.
• The handler's **return value becomes the tool result body** — the channel
  slash commands ignore (lisp.c:490) is the whole point here, and it is a
  bounded data path, not conversation injection. Bound: the `tiny_lisp_eval`
  output buffer, `TINY_LISP_HOST_RESULT_SIZE` (4 KiB, tinylisp.h:24).
• Registration (`ai-define-tool`) is itself effectful: allow it at load time
  and in human contexts, **refuse inside model-invoked handlers** (mirror the
  host_send gate), so the model cannot grow its own toolset mid-session.
• Schema prose is plugin-controlled text pinned into every request — the same
  trust class as repo files the model already reads, but persistent. Bound
  descriptions (256 bytes, like command descriptions) and label provenance in
  the emitted schema ("defined by a workspace Lisp plugin").
• Reject registration of a built-in tool name (mirror `is_builtin_command`,
  lisp.c:69) — the schema would otherwise carry duplicates.

## 1. Registration surface

```lisp
(ai-define-tool "web_search" "Search the web; returns title, URL, snippet per result."
                #'web-search "query" "limit")
```

• The function symbol comes third, the parameter names trail as plain
  words (the variadic tail must be last, matching `ai-define-command`'s
  trailing-symbol shape as closely as it can). C emits every parameter
  as string-typed JSON in the schema, and every declared parameter is
  required — optional parameters would need a default convention Lisp
  does not have, and `ai-tool-arg` returning nil for an absent one is
  the handler's business anyway. No JSON is authored or parsed in Lisp:
  handlers convert numbers themselves if a tool wants them.
• `(ai-tool-arg "query")` — the current call's argument text, nil when absent
  or when called outside a model-invoked handler (parks like `current_args`).
• Inside a model-invoked handler `(ai-args)` returns empty; inside a slash
  handler `(ai-tool-arg)` returns nil — one defun can back both fronts and
  tell them apart.
• Required sibling host: `(ai-shell-quote "text")` — single-quote escaping for
  interpolation into an ai-run command line. Without it, model-controlled
  argument text (a search query) becomes shell injection, and a trusted
  `curl` prefix (run.c:576) would auto-run the injected line without prompting.
  The host is ~30 lines of C and reusable by every plugin.

## 2. Dispatch and argument flow

• `tool.h`: add `TOOL_LISP` to the `ToolKind` enum (tool.h:24).
• `toolcall.c`: the name→kind chain (toolcall.c:123) gains a fallback — no
  built-in match, name found in the Lisp registry → `TOOL_LISP`. The raw
  arguments JSON must be captured verbatim into the call (bounded,
  `MAX_TOOL_ARGS` 16 KiB, def.h:52): built-in calls re-encode from typed
  C fields (toolcall.c:60-114), which Lisp tools do not have. A call the
  `--no-lisp-tools` flag refuses keeps `TOOL_LISP` through the parse and
  flips to `TOOL_UNKNOWN` after it, so the model is told "unsupported
  tool" rather than "malformed arguments" — the arguments were fine, the
  flag is the refusal.
• `ai.c`: `tool_handlers[]` (dispatch.c:930) gains `{TOOL_LISP, handle_lisp_tool}`.
  The handler parses the captured arguments with cJSON once, parks the values
  for `(ai-tool-arg)`, evaluates `(handler)`, and returns the eval output as
  the tool result through `toolcall_append_result`. A failing tool must not
  kill the round: mirror the malformed-arguments error path (dispatch.c:999-1000) —
  `Error: tool <name>: <lisp error text>`.
• The ESC step hook is already wired (ai.c:1179-1180 passes
  `interrupt_is_pending`), so a runaway handler stops like any other tool.

## 3. Schema emission

The request builder's `tools` array (request.c:163-...) appends registry entries
after the built-ins; C generates each entry's JSON from name, description,
and the parameter list.

## 4. One-shot loading — the real behavioral change

Plugins auto-load only when `!one_shot` (ai.c:1181): one-shot runs "have no
prompt to type a command at." Tools invert the rationale — `-e` runs are
exactly where the model does tool work — so the auto-load must extend to
one-shot (and ui) sessions. The load-time tier stays safe-hosts-only, so this
widens **which files evaluate**, not what they can do at load; still, cloned
repositories' `.agents/lisp` code would start evaluating in every mode.
`-l/--load` files are unchanged (already loaded in every mode, ai.c:1192-1193).

## 5. What it buys — the search case composes

One handler, two fronts, no new transport in C (see enable-search.md §0:
this is the curl-delegate route, executable as pure plugin):

```lisp
;; .agents/lisp/search.l
(defun web-search ()
  (setq query (or (ai-tool-arg "query") (ai-args)))
  (ai-run (concat "curl -sS -G --max-time 20 "
                  "https://api.search.brave.com/res/v1/web/search"
                  " --data-urlencode " (ai-shell-quote (concat "q=" query))
                  " -H " (ai-shell-quote
                           (concat "X-Subscription-Token: "
                                   (or (ai-getenv "AI_SEARCH_API_KEY") "")))
                  " | jq -r '.web.results[:5][] | \"\\(.title)\\t\\(.url)\"'")))

(ai-define-tool "web_search" "Search the web via Brave; returns title and URL per result."
                #'web-search "query" "limit")
(ai-define-command "search" "search the web" #'web-search)
```

• curl does TLS and URL-encoding in the child (Landlock grants `/etc` for the
  CA bundle, landlock.c:102; network is unrestricted); `--data-urlencode`
  encodes, so no Lisp-side encoder is needed.
• jq compacts to fit the two nested 4 KiB bounds: ai-run returns a tail
  (lisp.c:343) and the handler result is the eval output (4 KiB). About five
  title+URL lines fit; snippets shrink the count.
• First call prompts, `t` trusts `curl` for the session (run.c:613).
• Costs carried: curl and jq are runtime dependencies (absent in scratch
  containers); the tool dies under `--no-shell` (lisp.c:304) — unlike a C
  `web_search`, which enable-search.md keeps alive there. That trade is the
  price of "no C changes at all."
• The runnable copy is `examples/search.l`: it reads `AI_SEARCH_URL` for
  the engine endpoint, so a local mock returning the Brave reply shape is
  how the composition is tested without network or a key.

### Testing the example

Offline, no key and no network — `examples/searchmock.py` provides both
stand-ins:

```sh
python3 tools/ai/agent/examples/searchmock.py engine &   # Brave stand-in, 8123
python3 tools/ai/agent/examples/searchmock.py model \
  > /tmp/searchmock-model.log 2>&1 &                     # model stand-in, 8124
mkdir -p /tmp/searchtest/.agents/lisp
cp tools/ai/agent/examples/search.l /tmp/searchtest/.agents/lisp/

# human front: /search, approve the curl pipeline with a (or t to trust curl)
printf '/search rust async\n\na\n/exit\n\n' | \
  AI_SEARCH_URL=http://127.0.0.1:8123/search AI_API_URL=http://127.0.0.1:9/v1 \
  tools/ai/agent/ai -C /tmp/searchtest

# model front: the mock model issues the web_search call; the log shows
# the schema it was handed and the tool result that rode back
AI_SEARCH_URL=http://127.0.0.1:8123/search AI_API_URL=http://127.0.0.1:8124/v1 \
  tools/ai/agent/ai -C /tmp/searchtest --full-access \
  -e "search the web for rust async"
cat /tmp/searchmock-model.log
```

The composition is also pinned by
`test/test_ai.py::test_example_search_plugin_composes_offline`
(`make test-ai`): it installs the shipped example file, stands up the
engine mock on an ephemeral port, runs the model call, and asserts the
compacted results rode back — skipping cleanly where curl or jq is
missing.

Two constraints the offline runs surfaced: the pipeline's executables
must live where the exec child's Landlock rules grant execution (`curl`
in /usr/bin and `jq` in /usr/local/bin run; a helper script in /tmp
scratch is refused — the /tmp rule is read/write without execute, "not
for planting binaries"), and a live run needs an engine key
(`AI_SEARCH_API_KEY` for Brave; keyless DDG is bot-walled from this
egress IP).

## 6. Implementation TODO Checklist

### Phase 1: Registry and trust context (lisp.h / lisp.c)
• [x] `LispTool` table (name, description, params, function, source) with the
      same replace-on-reregister semantics as commands; count/at accessors.
• [x] Hosts: `ai-define-tool`, `ai-tool-arg`, `ai-shell-quote`.
• [x] The `in_tool_handler` context flag; gate `host_send` / `host_complete`
      to refuse it; allow `host_run` (approval path unchanged); refuse
      `ai-define-tool` inside it.
• [x] Reject built-in tool-name collisions and oversize descriptions.

### Phase 2: Dispatch wire-up (toolcall.c / ai.c / tool.h)
• [x] `TOOL_LISP` kind; registry fallback in the name match; raw-arguments
      capture with a bound.
• [x] `handle_lisp_tool` in `tool_handlers[]`; result via
      `toolcall_append_result`; error path per §2.
• [x] Schema append from the registry in the request builder.

### Phase 3: Loading and flags
• [x] Extend `lisp_load_plugins` to one-shot and ui sessions (ai.c:1181).
• [x] `--no-lisp-tools` to strip registry tools from the schema (mirrors
      `--no-shell`), for runs that want the built-in set only.
• [x] `/plugins` lists tools beside commands; usage text.

### Phase 4: Verification & build
• [x] Unit tests: registry replace/collision rules, `(ai-tool-arg)` parking
      and context nils, `ai-shell-quote` quoting table, trust gating matrix
      of §0.
• [x] Suite e2e: a fixture plugin defining a tool, one-shot `-e` run whose
      model call round-trips the tool (the existing e2e fixture pattern).
• [x] `build.sh -p`; `ldd ./ai` reports "not a dynamic executable"; ~300
      lines of C, no new vendored code.

## 7. Close-out notes — what shipped vs. this brief

Deviations from the draft, all deliberate:

• **Signature** (§1 above): function symbol third, parameter names as the
  trailing variadic plain-word list, not a single comma-separated string.
• **Registry bounds**: description 256 bytes as drafted; at most 8
  parameters, each a plain word (lisp.h:27).
• **Schema provenance not labeled**: §0 floated tagging each entry's
  description with "defined by a workspace Lisp plugin"; the emitted schema
  carries the plugin's own description only. `/plugins` names the defining
  file, which was judged enough.
• **All declared parameters are required** in the schema (see §1).
• **`--no-lisp-tools` propagates to subagents** (run.c:331): a parent run
  that stripped plugin tools does not let a `task` child re-grow them.
• **Plugins load in every mode now** — interactive, ui, and one-shot (§4);
  the previous `!one_shot` skip became a load warning instead.

Review fixes folded in during maintainer close-out:

• `ai-define-tool` refuses inside a model-invoked handler (the §0 matrix
  row the first patch dropped; without it the model grows its own toolset).
• `handle_lisp_tool` prints `[AI runs lisp tool]: <name>` — the label every
  other tool prints, so an approval prompt an `ai-run` handler raises has
  its tool context around it.
• A failing handler rides back as `Error: tool <name>: <lisp error text>`
  (§2's format, names the tool).
• The `--no-lisp-tools` refusal classifies as unsupported after the
  argument parse (§2 above), not malformed.
• The tool result renders raw (`tiny_lisp_eval_raw`): the handler's
  return value is data for the model, so a string rides back as its own
  bytes — tabs and newlines as themselves — instead of the quoted,
  escape-laden printed form; pinned by the search e2e test.
• `make test-ai` had been dead since `run_agent` gained its scratch
  HOME: every test in test_ai.py AttributeError'd on the unborrowed
  `scratch_home` helper (the target is excluded from `make test`, so
  nothing noticed). The borrow list now includes it, and the target runs
  four tests green.

Residuals, by design (see also the search trade in §5): no `let` and no
string↔number conversion in tinylisp (handlers use `setq` globals), the
4 KiB host-result bound double-bites `ai-run` tails and tool results, and
a Lisp JSON bridge (`read`/`ai-json`/`equal`) would remove the `jq`
dependency from typical plugins — candidates for future TODOs.
