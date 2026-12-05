# Structured Task State [DONE]

Goal:

- Replace the retired freeform `plan(checklist)` tool with `task_state`,
  a structured task list the model maintains across rounds: each task
  has an id, a title, a status (`pending`, `in_progress`, `done`,
  `failed`), and `depends` edges naming the ids that must be `done`
  first — a bounded DAG, not prose.
- Two argument forms for the two moments of a task: `replace` swaps in
  the whole list when the plan itself changes; `updates` applies
  incremental changes (a field an update carries is the field it edits,
  an update on a fresh id with a title adds the task). An empty
  `replace` clears the state, as does `/new`.
- The agent — not the model's memory — keeps the state: every change is
  validated (ids, duplicates, statuses, unknown dependencies, cycles),
  echoed, logged to the transcript, and re-rendered with the blocked and
  next-actionable facts the model would otherwise have to re-derive
  from pruned history.
- The latest state is pinned into every later request as the last
  trailing system message, so the task thread survives context pruning;
  a rejected call leaves the previous state untouched, and every
  rejection reaches the model as a specific error it can act on.

```
 model ── task_state(replace|updates) ──► tasks_apply() ──► static task_list
   ▲                │                        (scratch copy, validate, commit)
   │                └─► [Task state updated]: + rendered body (stdout)
   │
   ├── session_log_tasks(): {"role":"_tasks","content":"{\"tasks\":[…]}"}
   │   (one record per change; on resume the latest wins)
   │
   └── every build_request() appends the last trailing system message:
       {"role":"system","content":"TASK STATE (…)\n<rendered list>"}
       (per-request state, never a conversation message: it cannot
        duplicate, go stale, or be dropped)
```

Design decision — in-process arrays + JSONL, not SQLite:

- The access pattern is single-writer, whole-list, bounded: a static
  `TaskEntry task_list[MAX_TASKS]` (64 tasks, 8 deps each) covers every
  query the agent or model can make, with no query language to feed an
  injection and no schema to version.
- SQLite would break the zero-dependency static-musl identity for no
  gain: crash safety is already solved (transcript lines are flushed and
  fsynced per record; a torn line is skipped on resume), and a database
  file cannot ride the ephemeral no-`.ai/` default the way `_tasks`
  records do.
- Subagents stay isolated by design: they get their own empty in-process
  state, and the child's transcript (if any) is the parent's tool
  result.

Implementation notes:

- `tasks.c` is the whole module: two-pass `build_replace` (pass one
  checks ids and shape, pass two fills fields with the whole-list scope
  so a task may depend on one declared later), sequential `build_updates`
  on a scratch copy, a three-color DFS cycle check, `task_unmet_count`,
  and the render with the status column, `(blocked by: … (failed))`
  annotations, and the `Next actionable:` footer. Sizes:
  `MAX_TASK_ARGS` 16 KiB input, `MAX_TASK_JSON` 64 KiB canonical record,
  `MAX_TASK_RENDER` 24 KiB rendered pin.
- Tool-call arguments for `task_state` ride as their raw JSON text in
  `ToolCall.task_args` (validated as an object), so every rule lives in
  tasks.c and each rejection is a specific error result, not the generic
  malformed-arguments reply. Error texts name ids and rules only, never
  model text, so they need no display escape.
- `msg_append_context` pins blocks in order — summary, legacy plan,
  task state last, each separating itself with commas — and
  `msg_resume` restores `_tasks` records (latest wins, restore is
  silent; the final list prints once after replay). `msg_clear`
  (`/new`) drops the state. Compaction rewrite logs the state so
  `--continue` resumes it.
- Legacy transcripts: `_plan` records still replay read-only under a
  reworded header that says a `task_state replace` supersedes them; plan
  tool_calls inside replayed history are inert JSON.
- TUI: the `[Task state` markers route to the thoughts pane with the
  magenta label style; a new state block replaces its predecessor
  (`drop_state_block`/`replace_state_block`), `[Task state cleared]`
  and `[context reset]` drop the block. The tty echoes every update.
- `--no-shell` keeps `task_state` (analyst mode: file tools and state);
  the system prompt, `--help`, and the unsupported-tool message name it.

Manual test examples:

```sh
cd tools/ai/agent
./ai -e 'task_state: three steps with dependencies, then work through them'
# watch [Task state updated]: blocks: statuses in a column, blocked-by
# annotations, the Next actionable footer, and the pin surviving
# "[context] Dropped the oldest" lines
```

Status: C implementation, tests, and documentation complete; supersedes
enable-plan-tool.md.
