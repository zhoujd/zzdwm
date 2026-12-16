# Task State

The `task_state` tool for structured task state across rounds.

The `task_state` tool maintains structured task state across rounds: a
bounded list of tasks, each with an id, a title, a status — `pending`,
`in_progress`, `done`, or `failed` — and `depends` edges naming the ids
that must be `done` first. Two argument forms cover the two moments of a
task: `{"replace": [...]}` swaps in the whole list when the plan itself
changes, and `{"updates": [...]}` applies incremental changes — a field
an update carries is the field it edits, an update on a fresh id with a
title adds the task, and an empty `replace` clears the state, as does
`/new`. The agent validates every change before committing it: ids,
duplicates, statuses, unknown dependencies, and dependency cycles are
each rejected with a specific error the model can act on, and a rejected
call leaves the previous state untouched. Each committed change prints
`[Task state updated]:` with the rendered list — statuses in a column,
open tasks with unfinished dependencies annotated `(blocked by: ...)`,
and a footer naming what is actionable now — and the result carries the
same list back to the model. The latest state is pinned into every later
request as the last system message, so the task thread survives context
pruning without re-reading a file, and it is recorded in the session
transcript (role `_tasks`) so `--continue`/`--resume` restore it; when a
transcript holds several records the latest wins. The tool moves only
agent-held state — it runs nothing and touches no files, so it needs no
approval. In the TUI a new task-state block replaces the previous one in
the thoughts pane, so the pane shows only the latest list; the tty still
echoes every update. Transcripts saved before the structured state carry
the retired `plan` tool's checklist (role `_plan`); those replay read-only
with their own header, and a `task_state replace` supersedes one.
