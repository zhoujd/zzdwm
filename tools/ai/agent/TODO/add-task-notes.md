# Add a notes field to the task state

Status: done (2026-12-11) — the steering round additionally moved
the request-side task_json buffer to static storage: 131 KiB on the
musl worker thread's 128 KiB stack segfaulted every task_state run
on the published binary, while glibc's 8 MiB secondary stacks hid it
from the gcc suite.

Goal:

- Compaction folds the working detail behind a pending patch, not just
  the patch history. Observed directly in the json-bridge supervised
  run (2026-12-10): after each fold the model re-extracted the same
  patch sites for three hours — the exact SEARCH/REPLACE context
  (insertion points named by neighboring functions, hunk sketches, the
  test matrix with what each pins) lived only in messages[]. The
  applied-patches worklog (add-compaction-worklog.md, done) pins what
  has landed; nothing pins what is still pending.
- The task list is already the compaction-proof store the model
  reaches for: pinned whole into every request as the last system
  message (msg.c:971-986, tasks_render), logged to the transcript as
  `_tasks` (session.c:541) and restored on `--continue`/`--resume`,
  cleared by `/new`. In the compaction-worklog run the model used
  task_state sixteen times and never wrote the scratch plan file the
  maintainer's prompt suggested — the tool is the natural home for
  this; a parallel mechanism would fight it.
- What the list carries today is the skeleton — id, title, status,
  depends (tasks.c:34). One bounded string per task closes the gap.

Proposal:

- Each task gains an optional `notes` string. It rides everything the
  list already rides: `replace` and `updates` accept it like any other
  field (an update carrying only notes edits only notes), validation
  rejects oversize with the MAX_TASK_TITLE-style error naming the task
  and the bound, `tasks_state_json` carries it so transcript restore
  and `--continue` recover it, and `/new` clears it with the rest.
- The tool description (request.c:209-218) gains one clause: notes holds the
  working detail a later round needs after pruning — insertion points,
  hunk sketches, the test matrix. The system prompt's task_state
  sentence is untouched; the tool's own description is where the model
  learns the affordance.
- The pinned render is bounded (msg.c:964 sizes the request block from
  MAX_TASK_RENDER): either the per-task render truncates notes or the
  bounds are re-sized. A genuine decision for the run — pick one and
  pin it with a test either way.

Residuals, deliberately left:

- The prompt-sentence variant — tell the model to keep a scratch plan
  file and re-read it, riding the pinned-reads ledger — is considered
  and set aside: the workspace is deliberately never written to
  (move-sessions-to-home), `.ai/` is no longer gitignored, and a read
  pin caps at MAX_LEDGER_BYTES. The task pin is the same bargain
  without the file.
- Notes carry pointers, not file contents: function names, anchors,
  the shape of the hunk. The full text is still a read away — the same
  trade the read ledger and the worklog make.

Implementation sketch:

- `char notes[MAX_TASK_NOTES]` in TaskEntry (tasks.c:34) with the
  bound picked beside MAX_TASK_TITLE; parse and validate in the
  replace/updates paths (the house error style, tasks.c:106); render
  under the task line in tasks_render/tasks_render_body; carry in
  tasks_state_json; accept in tasks_restore.
- The schema and description clause at request.c:207-218.
- Tests in test_agent.py: notes round trip through replace and
  updates; an update carrying only notes leaves title and status
  alone; oversize rejected with the bound named; the request pin
  carries the notes text; a scripted resume restores them; the render
  truncation (or re-sized bound) behaves as the decision pinned.
