# Proposal: Lisp-Defined Agent Tools (`ai-define-tool`)

Status: Draft — design only, no code

## Goal
Let `.agents/lisp` / `~/.ai/lisp` plugins register model-visible tools beside
the human slash commands they define today: the Emacs shape, where one `defun`
serves the human (`/name`) and the model (tool schema) alike. A per-project
tool kit then exists without recompiling the binary.

## 0. Decision required first: the trust tier of a model-invoked handler

Lisp code gains a third evaluation context. Today: load-time (auto-discovered
plugin code, safe hosts only) and human-invoked (a typed `/command` handler or
a `--load` file, everything unlocked — lisp.c:44-56). The new one is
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
  slash commands ignore (lisp.c:489) is the whole point here, and it is a
  bounded data path, not conversation injection. Bound: the `tiny_lisp_eval`
  output buffer, `TINY_LISP_HOST_RESULT_SIZE` (4 KiB, tinylisp.h:23).
• Registration (`ai-define-tool`) is itself effectful: allow it at load time
  and in human contexts, **refuse inside model-invoked handlers** (mirror the
  host_send gate), so the model cannot grow its own toolset mid-session.
• Schema prose is plugin-controlled text pinned into every request — the same
  trust class as repo files the model already reads, but persistent. Bound
  descriptions (256 bytes, like command descriptions) and label provenance in
  the emitted schema ("defined by a workspace Lisp plugin").
• Reject registration of a built-in tool name (mirror `is_builtin_command`,
  lisp.c:68) — the schema would otherwise carry duplicates.

## 1. Registration surface

```lisp
(ai-define-tool "web_search" "Search the web; returns title, URL, snippet per result."
                "query,limit" #'web-search)
```

• Parameters are a comma-separated name list; C emits every parameter as
  string-typed JSON in the schema. No JSON is authored or parsed in Lisp:
  handlers convert numbers themselves if a tool wants them.
• `(ai-tool-arg "query")` — the current call's argument text, nil when absent
  or when called outside a model-invoked handler (parks like `current_args`).
• Inside a model-invoked handler `(ai-args)` returns empty; inside a slash
  handler `(ai-tool-arg)` returns nil — one defun can back both fronts and
  tell them apart.
• Required sibling host: `(ai-shell-quote "text")` — single-quote escaping for
  interpolation into an ai-run command line. Without it, model-controlled
  argument text (a search query) becomes shell injection, and a trusted
  `curl` prefix (run.c:575) would auto-run the injected line without prompting.
  The host is ~30 lines of C and reusable by every plugin.

## 2. Dispatch and argument flow

• `tool.h`: add `TOOL_LISP` to the `ToolKind` enum (tool.h:23).
• `toolcall.c`: the name→kind chain (toolcall.c:122) gains a fallback — no
  built-in match, name found in the Lisp registry → `TOOL_LISP`. The raw
  arguments JSON must be captured verbatim into the call (bounded, ~4 KiB):
  built-in calls re-encode from typed C fields (toolcall.c:59-113), which
  Lisp tools do not have.
• `ai.c`: `tool_handlers[]` (ai.c:1340) gains `{TOOL_LISP, handle_lisp_tool}`.
  The handler parses the captured arguments with cJSON once, parks the values
  for `(ai-tool-arg)`, evaluates `(handler)`, and returns the eval output as
  the tool result through `toolcall_append_result`. A failing tool must not
  kill the round: mirror the malformed-arguments error path (ai.c:1381) —
  `Error: tool <name>: <lisp error text>`.
• The ESC step hook is already wired (ai.c:2078 passes
  `interrupt_is_pending`), so a runaway handler stops like any other tool.

## 3. Schema emission

The request builder's `tools` array (ai.c:447-...) appends registry entries
after the built-ins; C generates each entry's JSON from name, description,
and the parameter list.

## 4. One-shot loading — the real behavioral change

Plugins auto-load only when `!one_shot` (ai.c:2080): one-shot runs "have no
prompt to type a command at." Tools invert the rationale — `-e` runs are
exactly where the model does tool work — so the auto-load must extend to
one-shot (and ui) sessions. The load-time tier stays safe-hosts-only, so this
widens **which files evaluate**, not what they can do at load; still, cloned
repositories' `.agents/lisp` code would start evaluating in every mode.
`-l/--load` files are unchanged (already loaded in every mode, ai.c:2084).

## 5. What it buys — the search case composes

One handler, two fronts, no new transport in C (see enable-search.md §0:
this is the curl-delegate route, executable as pure plugin):

```lisp
;; .agents/lisp/search.l
(defun web-search ()
  (setq query (or (ai-tool-arg "query")
                  (if (equal (ai-args) "") nil (ai-args))))
  (ai-run (concat "curl -sS -G --max-time 20 "
                  "https://api.search.brave.com/res/v1/web/search"
                  " --data-urlencode " (ai-shell-quote (concat "q=" query))
                  " -H " (ai-shell-quote
                           (concat "X-Subscription-Token: "
                                   (or (ai-getenv "AI_SEARCH_API_KEY") "")))
                  " | jq -r '.web.results[:5][] | \"\\(.title)\\t\\(.url)\"'")))

(ai-define-tool "web_search" "Search the web via Brave; returns title and URL per result."
                "query,limit" #'web-search)
(ai-define-command "search" "search the web" #'web-search)
```

• curl does TLS and URL-encoding in the child (Landlock grants `/etc` for the
  CA bundle, landlock.c:101; network is unrestricted); `--data-urlencode`
  encodes, so no Lisp-side encoder is needed.
• jq compacts to fit the two nested 4 KiB bounds: ai-run returns a tail
  (lisp.c:342) and the handler result is the eval output (4 KiB). About five
  title+URL lines fit; snippets shrink the count.
• First call prompts, `t` trusts `curl` for the session (run.c:612).
• Costs carried: curl and jq are runtime dependencies (absent in scratch
  containers); the tool dies under `--no-shell` (lisp.c:303) — unlike a C
  `web_search`, which enable-search.md keeps alive there. That trade is the
  price of "no C changes at all."

## 6. Implementation TODO Checklist

### Phase 1: Registry and trust context (lisp.h / lisp.c)
• [ ] `LispTool` table (name, description, params, function, source) with the
      same replace-on-reregister semantics as commands; count/at accessors.
• [ ] Hosts: `ai-define-tool`, `ai-tool-arg`, `ai-shell-quote`.
• [ ] The `in_tool_handler` context flag; gate `host_send` / `host_complete`
      to refuse it; allow `host_run` (approval path unchanged); refuse
      `ai-define-tool` inside it.
• [ ] Reject built-in tool-name collisions and oversize descriptions.

### Phase 2: Dispatch wire-up (toolcall.c / ai.c / tool.h)
• [ ] `TOOL_LISP` kind; registry fallback in the name match; raw-arguments
      capture with a bound.
• [ ] `handle_lisp_tool` in `tool_handlers[]`; result via
      `toolcall_append_result`; error path per §2.
• [ ] Schema append from the registry in the request builder.

### Phase 3: Loading and flags
• [ ] Extend `lisp_load_plugins` to one-shot and ui sessions (ai.c:2080).
• [ ] `--no-lisp-tools` to strip registry tools from the schema (mirrors
      `--no-shell`), for runs that want the built-in set only.
• [ ] `/plugins` lists tools beside commands; usage text.

### Phase 4: Verification & build
• [ ] Unit tests: registry replace/collision rules, `(ai-tool-arg)` parking
      and context nils, `ai-shell-quote` quoting table, trust gating matrix
      of §0.
• [ ] Suite e2e: a fixture plugin defining a tool, one-shot `-e` run whose
      model call round-trips the tool (the existing e2e fixture pattern).
• [ ] `build.sh -p`; `ldd ./ai` reports "not a dynamic executable"; ~300
      lines of C, no new vendored code.
