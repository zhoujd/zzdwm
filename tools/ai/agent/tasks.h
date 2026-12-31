/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_TASKS_H
#define AI_TASKS_H

#include <stddef.h>

/* The structured task state: the task_state tool's ordered list of tasks
   with a status and optional dependency edges, held by the agent itself
   so it survives tool rounds, user turns, and context pruning. The model
   declares the list once (replace) and then keeps it current with small
   delta updates (updates); the agent validates every id, status, and
   edge — cycles are rejected — and renders the state with the facts the
   model cannot remember across rounds: which tasks are blocked on
   unfinished dependencies and which are actionable next.

   Persistence rides the session transcript like the plan did: each
   committed change is logged as one _tasks record (the canonical state
   JSON, last one wins on --resume/--continue), and /new drops the state
   with the conversation. */

/* Apply one task_state tool call. `arguments` is the raw JSON argument
   text (validated only as a JSON object by the call parser); every
   structural rule lives here. On success the state is committed, echoed
   to the human, and logged to the transcript; on failure the state is
   unchanged and `error` holds a bounded, model-readable reason. Returns
   0, or -1 on failure. */
int tasks_apply (const char *arguments, char *error, size_t error_capacity);

/* Whether a task list is active and must be pinned into requests. */
int tasks_active (void);

/* The number of tasks in the active list (0 when inactive). */
int tasks_count (void);

/* Drop the state without logging (a fresh conversation via /new). */
void tasks_clear (void);

/* The pinned system-message text: header plus one line per task with
   the computed blocked/next-actionable facts. Returns NULL when no
   list is active. */
const char *tasks_render (void);

/* The same rendering without the pinned header, for the tool result's
   immediate confirmation of what was committed. NULL when inactive. */
const char *tasks_render_body (void);

/* The canonical state JSON for the session transcript record. NULL when
   no list is active. */
const char *tasks_state_json (void);

/* The count of tasks that are neither done nor failed, for the
   auto-steer nudges to cite a plan's pending work. */
int tasks_open_count (void);

/* The title of the first open task whose dependencies are all settled,
   so a nudge can name the next concrete step. NULL when every open
   task is blocked. */
const char *tasks_next_title (void);

/* Restore the state from one transcript record. Returns 0, or -1 when
   the record is malformed (the caller counts it skipped, like a torn
   line). */
int tasks_restore (const char *text);

#endif
