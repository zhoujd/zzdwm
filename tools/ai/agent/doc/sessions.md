# Sessions

Opt-in sessions, listing them, and exporting the conversation.

Sessions are opt-in: a plain run is ephemeral — no transcript is written and
nothing is ever created in the workspace, so scratch workspaces, read-only
trees, and `git status` stay clean. `-S <name>` (or `--session <name>`)
persists the conversation in the workspace's store, the
`~/.ai/projects/<workspace-slug>` directory whose slug is the workspace path
with every `/` turned into `-`: non-system messages
(including bounded tool results and task-state records) are appended one JSON
object per line, flushed and synced per message, as `<name>.jsonl`. The name
must be a plain
filename part of 1 to 128 bytes — anything containing `/`, or the entries
`.` and `..`, is a usage error, since the name becomes a file in the store.
Delegated task transcripts live in the same store, under `tasks/`, where
`--list` and `--continue` never offer them.
`--continue` replays a saved session before the first request — with
`-S <name>` that session, without it the most recently modified `.jsonl`
in the workspace's store — and `--resume <file>` resumes
a specific transcript and keeps appending to it, which is also how a legacy
`<workspace>/.ai` transcript from before the store stays reachable; both work
in one-shot mode
and are forwarded by the TUI. `-S` and `--resume` are mutually exclusive: a
path already names a session. Replayed messages re-enter the conversation
verbatim through the usual `MAX_MESSAGES` pruning window, the active task
state (plus a legacy plan recorded by the retired `plan` tool, replayed
read-only), a compacted summary, and the undo journal are restored, and a
torn final line from a crash is skipped rather than fatal. A transcript
that ends mid-round strands its trailing tool calls without results;
resume pairs each unanswered call with a placeholder tool result in the
replayed window — the transcript itself stays dangling and every resume
repairs it again — and prints a `[session]` notice counting the repairs,
so a strict endpoint accepts the replayed shape. `--continue` with no
saved session starts fresh — still recording when `-S` named one,
ephemeral otherwise. `/new` restarts the transcript, so a later
`--continue` replays what was on screen rather than replaced context.

One `[landing]` line closes every run, one-shot and interactive alike: the
history commands it executed — commits, tags, pushes, the last commit's
subject — with the worktree state from a read-only probe. An interactive run
prints it at the final idle prompt before exit, so `/exit` and Ctrl-C land on
the same answer; [One-Shot Mode](one-shot.md) details the line.

The undo journal rides the transcript with its own records: every journaled
patch is logged as an `_undo` line carrying the patch text verbatim plus the
files it touched, the hunk count, and the first change line, and every
`/undo` pop as an `_undopop` line, so `--continue` rebuilds the stack
exactly — an entry that was undone restores no journal slot and withdraws
its worklog line, because the pop record corrects both. A record too wide
to replay is skipped rather than truncated, costing that undo slot, not its
meaning. Compaction re-logs the journal's records beside the ledger it
already re-logs, so a folded session keeps its undo depth, and `/new`
clears the journal with the transcript.

`ai --list` — `ai tui --list` does the same before the interface starts —
prints one line per saved transcript in the workspace's store, newest first:
the name, mtime, size, and a buffered line count, with non-`.jsonl`
neighbors left out; an
empty history prints a quiet no-sessions note. `ai --prune <days>` (or
`ai tui --prune <days>`) deletes transcripts older than a whole number of
days — bare `30` or `30d`, nothing finer — after a y/N confirmation read
from the terminal, so piped input can never confirm a deletion; with no
controlling terminal it refuses instead of blocking. Both verbs run after
`-C` resolves the workspace, exit before any conversation or session file
exists, and stand alone against `-S`, `--continue`, and `--resume`.

`/export [file]` writes the live conversation as readable Markdown:
user and assistant turns as `## User` / `## Assistant` sections, each
tool call and its result in one fenced block. The default target is a
`.md` beside the transcript — in the store, or beside an external
`--resume` transcript — or `conversation.md` in the working
directory; an explicit path is used verbatim and an existing file is
overwritten. An empty conversation writes no file and says so.
