# Add let and let* to tinylisp

Status: done (2026-12-10) — shipped as proposed, with one deviation: `let`
and `let*` are special forms in tinylisp.c's evaluator (bindLet), not
compiler macros. The old prelude shipped a shadowing `let` macro that
bypassed bindLet's validation on the compiled/defun path, so that macro
was removed; `dotimes`, which expanded into `let`, still works through
the real form. `let` evaluates all values in the enclosing environment
and runs the body as an implicit progn in a child frame; `let*` sees the
frame built so far. Malformed bindings raise errors naming the binding —
`(bad) is not a (symbol value) binding`. Covered by test_lisp.py
(let scoping/mutation/shadowing, let* sequencing, five malformed-binding
cases, and a dotimes regression).

Goal:

- Plugin handlers have no local bindings: the only scope is the global
  environment, so examples/search.l parks its query in
  `(setq query ...)` — a global that survives the handler, leaks into
  every later eval, and collides with any other defun that picks the
  same name. A handler calling a helper cannot hand it values without
  the same global.
- The classic form: `(let ((name value) (name value)) body...)` — one
  frame of new bindings evaluated in the current environment, pushed
  for the body's evaluation, gone after. The binding list is the shape
  every lisp user already knows, and readExpr parses it without new
  grammar. A single-binding `(let name value body...)` is the smaller
  alternative and is rejected: nested single-binding lets are the same
  feature at the cost of indentation, and nothing in the plugin corpus
  wants one binding badly enough to justify a second dialect.
- `let*` beside it, the Elisp pair: each binding's value evaluates
  against the frame the previous bindings already built, so a later
  binding can name an earlier one. Handlers are chains of dependent
  locals — the json-bridge composition (add-lisp-json-bridge.md) is
  `reply` from `ai-run`, then `json` split from `reply`, then the
  extract off `json` — and under parallel `let` that chain nests one
  level per link. The two share the frame shape and the body
  evaluation; they differ only in which environment a value
  initializes against.
- let is binding, not assignment: `setq` on a bound name writes the
  binding and dies with the frame, while `setq` on any other name still
  reaches the global; shadowing ends with the body. That distinction is
  the point — a handler's temporaries stop being session state.
- The environment is already an assoc chain (evalSetq walks it,
  tinylisp.c:1297); a let frame is a list of `(symbol . value)` pairs
  consed onto the front, so evalExpr's lookup finds the frame before
  the globals.
- Shared embedder: tinylisp.c is compiled by MicroEMACS too; both
  forms are pure language with no host surface, so both embedders get
  them. The special-form table (tinylisp.c:1236-1245) and its
  PRIMITIVE_* enum gain two entries each, evalExpr gains two arms.

Implementation sketch:

- Special-form entry beside `progn` (tinylisp.c:1239): min 2 args
  (the binding list, one body form), unbounded max (trailing body is
  an implicit progn).
- evalLet: walk the binding list — each entry a two-element list,
  symbol first, else an exception; evaluate the value in the *outer*
  environment, cons the pair onto the frame (so bindings are all
  initialized against the env let was called in, not each other), then
  evaluate the body as a progn in the extended environment,
  tail-calling the last form the way evalProgn does (tinylisp.c:1288).
- evalLetStar: the same walk, but each value evaluates against the
  frame built so far — the single pass, and the simpler of the two:
  no pre-built frame, just cons-as-you-go, one environment handed to
  the body at the end.
- Tests in test/test_lisp.py beside the language tests: the body sees
  its binding, a binding shadows a global of the same name, the global
  is unchanged after the body, two bindings in one list both resolve,
  setq inside the body writes the global, and a nested let shadows an
  outer let's name. let* cases: a later binding names an earlier one,
  and the same two bindings under plain `let` pick up the outer
  environment instead — a pinned distinction, not an accident.
