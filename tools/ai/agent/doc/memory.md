# Memory

The `memory` tool and its per-project fact store.

The `memory` tool keeps a small durable store of project facts beside the
conversation. A memory is one Markdown file named for its kebab-case name,
with a one-line description in a front-matter header and the fact itself as
the body, and `MEMORY.md` indexes them all. Everything is validated before
a path is touched: names are at most 64 lowercase letters, digits, and
single hyphens, a description is one line of at most 512 characters, the
content is at most 8192, and the store saturates at 128 memories — though
saving over a name already held always works. A save lands through a
temporary file renamed into place, so a failure leaves the previous memory
intact, and a delete drops the file and rewrites the index. The store lives
under `$HOME/.ai/projects/` in a per-directory slot — the working path with
`/` replaced by `-` — so each project's facts stay separate, and the whole
projects tree is a built-in read-only root (doc/workspace.md):
`read_file` reaches it because it is granted, not through a special
case, and `search_replace` writes there are refused. Every
run pins the index into the conversation as a system message, so memories
ride along through context resets and `--continue` without the model
re-reading the store, and `/memory` prints the same listing for the human.
In the TUI the `[AI memory tool]` request line joins the other tool calls
in the commands pane while the `[memory]` result line lands in the thoughts
pane.
