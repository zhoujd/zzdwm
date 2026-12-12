# Proposal: a Lisp JSON bridge (read, ai-json, equal)

Status: Done — read/assoc primitives in tinylisp.c and ai-json host in lisp.c landed; equal and nth are C primitives now (structural compare; 0-based nth returning nil past the end), their shadowing prelude defuns deleted, covered by string/list matrix tests; examples/search.l shells out to curl only, parses with read+ai-json+assoc instead of jq, walks its results with nth, and rejects an empty query with equal; rewritten e2e, suite green

## Goal

Move JSON extraction into lisp so typical plugins drop their second
external dependency. The search example today pipes curl's reply
through jq purely to compact it into the tool-result bound
(examples/search.l); with a read primitive, an ai-json host, and the
comparison/extraction primitives that make the parsed structure usable,
extraction and compaction become lisp and jq goes away — curl remains
the only exec.

## The pieces

JSON maps onto sexps almost 1:1: object → alist of `("key" . value)`
pairs, array → list, `true` → t, `false`/`null` → nil, number →
TYPE_NUMBER, string → lisp string. Four additions carry it:

• `read` — a tinylisp primitive (pure language, shared with MicroEMACS):
  parse ONE form from a string using the reader eval_source already
  drives (the stream over a buffer, tinylisp.c:2592-2606). read is to
  strings what the loader is to files; it returns the object, and
  trailing text after the form is an exception, matching the loader's
  "unexpected data after expression" rule.
• `ai-json "text"` — an AI-only host (hosts[] table, lisp.c:732): parse
  the text with the vendored cJSON and print it as s-expression source
  text. The host ABI carries strings, so the round trip is
  read-of-print — two steps, but each is trivial and the grammar lives
  in C that already exists. false and null both render nil; for
  extraction-style use (assoc) presence is the question, and a plugin
  that cares about false-vs-absent can check assoc's pair tail.
• `equal` — a structural comparison primitive: strings by content,
  numbers by value, conses recursively, t/nil by identity. The
  relational `=` (tinylisp.c:1302) is numbers-only and `eq` is atom
  identity; nothing compares strings today, which the /ask-style
  fallbacks keep working around.
• `assoc` and `nth` — extraction helpers; neither exists
  (the primitives table, tinylisp.c:1270-1308). `(assoc "key" alist)`
  returns the pair or nil; `(nth n list)` returns the n-th element.
  Without them the bridge's value drops sharply.

## The composition

```lisp
;; extracting one title from a search reply, jq gone — let* (now shipped,
;; add-lisp-let.md) carries the dependent chain as one form
(let* ((reply (ai-run "curl -sS -G ... "))      ;; text, status header + JSON
       (json (nth 1 (split reply "\n"))))       ;; strip the status header line
  (cdr (assoc "title" (nth 0 (read (ai-json json))))))
```

The strip is real and stays explicit: ai-run's return carries
`[command completed] exit status 0.` by design (it is a human-facing
message too), so the bridge does not grow an ai-run option — the
plugin splits and drops the header, one split call.

## Residuals, deliberately left

• The 4 KiB host-result bound double-bites: ai-run returns a tail
  (front-cut, where the first results live) and the tool result is the
  eval output. Payloads must stay small or be limited server-side
  (`count=5` style). Raising or accumulating the AI-side
  TINY_LISP_HOST_RESULT_SIZE (tinylisp.h:24) is its own future brief —
  buffer sizing interacts with static memory (MAX_EVAL_CONTEXTS 32
  contexts each carrying output, tinylisp.c:85), and the bridge is
  useful without waiting for it.
• read-of-print is two steps because the host ABI is strings-only;
  a structured host return would change the shared ABI for one caller.
  Not worth it yet.

## Implementation TODO checklist

• [x] `read` primitive in tinylisp.c (reader reuse; trailing-text
      exception), pinned by tests: form round trip, nested structure,
      trailing text rejected.
• [x] `equal`, `assoc`, `nth` primitives, each with the string/list
      matrix tests.
• [x] `ai-json` host in lisp.c on cJSON: objects, arrays, nesting,
      escapes, true/false/null/number rendering — snapshot-style tests
      against fixed input strings.
• [x] One plugin in test/test_lisp.py driving a tool handler through
      read+ai-json+assoc end to end.
• [x] Rewrite examples/search.l without jq; its e2e test drops the jq
      dependency and the skipUnless narrows to curl.
