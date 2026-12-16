# Lisp Plugins

Lisp plugins: human-typed slash commands written in Tiny Lisp.

Lisp plugins add human-typed slash commands written in the Tiny Lisp
interpreter — the same bytecode compiler and stack VM embeds,
kept here as a self-contained copy that may grow with the agent — with
`defmacro`, the binding forms `let` and `let*`, the numeric primitives
`number-to-string` and `string-to-number`, and the string primitives
`string-length`, `substring`, `concat`, and `split`. At startup the agent
evaluates `.agents/lisp/*.l`
from the working directory, then `~/.ai/lisp/*.l` (`.lisp` and `.mel`
count too). Files load in sorted name order within budgets of 64 files
and 256 KiB each, a user-level file whose name a project plugin already
uses is skipped, and one that fails to parse or evaluate leaves a
warning without aborting startup — a broken plugin never blocks the
agent. One-shot runs skip plugin loading entirely.

`-l <file>` (or `--load <file>`) evaluates one more Lisp file at
startup: up to 8 files, in command-line order, after the auto-loaded
directories — and unlike them it runs in one-shot mode too, so an `-e`
run can still load customizations. The paths resolve inside the
workspace after `-C` changes directory, and the TUI forwards the flag to
its backend. A `--load` file is named by the human on the command line,
so it is trusted like a typed `/command`: `ai-send`, `ai-run`, and
`ai-complete` answer while it evaluates (`ai-run` still passes the
approval gate), which lets a startup file inject context ahead of the
one-shot prompt — auto-discovered plugin code keeps none of those. A
`--load` file that cannot be opened or read is a startup error (exit
status 1), while one that fails to evaluate only warns and the session
continues, like a plugin. Whenever any Lisp commands are loaded, the
startup banner's tail names them — `Lisp plugins: N command(s) loaded;
/plugins lists them.` — in the plain terminal and in the TUI, which
shows the backend banner; with none loaded the line is absent so the
default banner keeps its height.

A plugin registers a command with
`(ai-define-command "name" "description" #'handler)` — the name must be
a plain word and cannot shadow a built-in command — and `/plugins`
lists what loaded with each source file. Typing `/name argument` runs
`(handler)` with the argument text available through `(ai-args)`. The
return value is ignored by design: handlers report to two different
readers, `ai-print` for the human and `ai-send` for the model.

Handlers call host functions: `ai-read-file` and `ai-list-dir` read
inside the workspace scope, `ai-getenv` reads the environment,
`ai-print` displays text, `ai-send` records text the next request sees
tagged as Lisp output the human requested (a `/command` run or a
`--load` startup file) rather than a tool result, `ai-run` runs a shell
command through the same approval and
Landlock path as model commands, and `ai-complete` makes one buffered
request to the configured endpoint and returns the answer text. The
last three are effectful and only work inside a command handler or a
`--load` file, so auto-loaded plugin code cannot run shells, contact
the endpoint, or inject conversation text on its own. A long-running
evaluation is interruptible the same way a model request is.
`examples/notes.l` is a small plugin showing the shape, from argument
parsing to context injection.
