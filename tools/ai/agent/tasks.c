/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The structured task state behind the task_state tool: a bounded,
   in-process list of tasks with statuses and dependency edges, the
   validation that keeps the list a DAG, the computed rendering pinned
   into every request, and the canonical JSON logged to the session
   transcript. The model re-thinks from scratch every round, so the
   agent — not the model's memory — is what keeps the state: each
   committed change is validated here, echoed, logged, and re-rendered
   with the blocked/next-actionable facts the model would otherwise have
   to re-derive from pruned history. */
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "def.h"
#include "json.h"
#include "session.h"
#include "tasks.h"
#include "util.h"

#define TASK_ID_MAX 9999

typedef enum
{
  TASK_PENDING,
  TASK_IN_PROGRESS,
  TASK_DONE,
  TASK_FAILED,
  TASK_STATUS_COUNT
} TaskStatus;

static const char *const status_names[TASK_STATUS_COUNT] = { "pending", "in_progress", "done", "failed" };

typedef struct
{
  int id;
  char title[MAX_TASK_TITLE];
  char notes[MAX_TASK_NOTES];
  TaskStatus status;
  int depends[MAX_TASK_DEPS];
  int dep_count;
} TaskEntry;

/* The committed state and the scratch list every change is validated
   into before it commits, so a rejected call leaves the state intact. */
static TaskEntry task_list[MAX_TASKS];
static int task_count;
static TaskEntry scratch_list[MAX_TASKS];

/* A status column is padded to the longest name, in_progress. */
#define STATUS_COLUMN 11

static int
find_task (const TaskEntry *list, int count, int id)
{
  int index;

  for (index = 0; index < count; index++)
    if (list[index].id == id)
      return index;
  return -1;
}

static int
status_from_string (const char *name, TaskStatus *status)
{
  int index;

  for (index = 0; index < TASK_STATUS_COUNT; index++)
    if (strcmp (name, status_names[index]) == 0)
      {
        *status = (TaskStatus)index;
        return 0;
      }
  return -1;
}

/* One JSON number to a bounded task id. */
static int
parse_task_id (const cJSON *item, int *id)
{
  if (!cJSON_IsNumber (item))
    return -1;
  if (item->valuedouble < 1.0 || item->valuedouble > (double)TASK_ID_MAX)
    return -1;
  if (item->valuedouble != (double)(int)item->valuedouble)
    return -1;
  *id = (int)item->valuedouble;
  return 0;
}

/* Read one task title into storage: present, non-empty, bounded. The
   probe copy keeps the emptiness check from trimming the stored bytes
   themselves. */
static int
parse_title (const cJSON *item, TaskEntry *task, int id, char *error, size_t error_capacity)
{
  char probe[MAX_TASK_TITLE];

  if (item == NULL || !cJSON_IsString (item))
    {
      snprintf (error, error_capacity, "task_state: task %d: a title is required", id);
      return -1;
    }
  if (copy_json_string (item, probe, sizeof (probe)) < 0)
    {
      snprintf (error, error_capacity, "task_state: task %d: the title is longer than %d bytes", id, MAX_TASK_TITLE - 1);
      return -1;
    }
  trim_spaces (probe);
  if (probe[0] == 0)
    {
      snprintf (error, error_capacity, "task_state: task %d: the title is empty", id);
      return -1;
    }
  return copy_json_string (item, task->title, sizeof (task->title)) < 0 ? -1 : 0;
}

/* Optional free-form working notes for a task. A missing field leaves
   the stored notes untouched, a string replaces them, and an empty or
   whitespace-only string clears them - the trim decides emptiness,
   exactly as in parse_title. */
static int
parse_notes (const cJSON *item, TaskEntry *task, int id, char *error, size_t error_capacity)
{
  char probe[MAX_TASK_NOTES];

  if (item == NULL)
    return 0;
  if (!cJSON_IsString (item))
    {
      snprintf (error, error_capacity, "task_state: task %d: notes must be a string", id);
      return -1;
    }
  if (copy_json_string (item, probe, sizeof (probe)) < 0)
    {
      snprintf (error, error_capacity, "task_state: task %d: the notes are longer than %d bytes", id, MAX_TASK_NOTES - 1);
      return -1;
    }
  trim_spaces (probe);
  /* The trimmed probe only decides emptiness here, as in parse_title:
     whitespace-only notes clear the field without a second copy, and
     real notes are stored raw, never trimmed. */
  if (probe[0] == 0)
    {
      task->notes[0] = 0;
      return 0;
    }
  return copy_json_string (item, task->notes, sizeof (task->notes)) < 0 ? -1 : 0;
}

/* Validate and copy the depends array of the task with `id` against the
   `scope` list: every edge must land on a task that exists there, no
   self edge, no duplicate edge, and at most MAX_TASK_DEPS of them. */
static int
parse_depends (const cJSON *item, TaskEntry *task, int id, const TaskEntry *scope, int scope_count, char *error,
               size_t error_capacity)
{
  const cJSON *entry;
  int position = 0;

  if (!cJSON_IsArray (item))
    {
      snprintf (error, error_capacity, "task_state: task %d: depends must be an array of task ids", id);
      return -1;
    }
  cJSON_ArrayForEach (entry, item)
  {
    int dep;
    int seen;

    if (parse_task_id (entry, &dep) < 0)
      {
        snprintf (error, error_capacity, "task_state: task %d: dependency ids must be integers from 1 to %d", id,
                  TASK_ID_MAX);
        return -1;
      }
    if (dep == id)
      {
        snprintf (error, error_capacity, "task_state: task %d cannot depend on itself", id);
        return -1;
      }
    if (find_task (scope, scope_count, dep) < 0)
      {
        snprintf (error, error_capacity,
                  "task_state: task %d: dependency %d does not exist; add that task first or use replace", id, dep);
        return -1;
      }
    for (seen = 0; seen < position; seen++)
      if (task->depends[seen] == dep)
        {
          snprintf (error, error_capacity, "task_state: task %d: duplicate dependency %d", id, dep);
          return -1;
        }
    if (position == MAX_TASK_DEPS)
      {
        snprintf (error, error_capacity, "task_state: task %d: more than %d dependencies", id, MAX_TASK_DEPS);
        return -1;
      }
    task->depends[position++] = dep;
  }
  task->dep_count = position;
  return 0;
}

/* Cycle check over a list: a depth-first search with the usual three
   colors. A node painted on the stack is an ancestor of the node being
   expanded, so an edge onto one is a real cycle, not a revisited
   subtree. With MAX_TASKS nodes and MAX_TASK_DEPS edges the walk is
   bounded and small. */
static int
check_cycles (const TaskEntry *list, int count, char *error, size_t error_capacity)
{
  char state[MAX_TASKS];
  int stack[MAX_TASKS];
  int index;

  memset (state, 0, sizeof (state));
  for (index = 0; index < count; index++)
    {
      int depth = 0;

      if (state[index] != 0)
        continue;
      state[index] = 1;
      stack[depth++] = index;
      while (depth > 0)
        {
          int current = stack[depth - 1];
          int edge;
          int advanced = 0;

          for (edge = 0; edge < list[current].dep_count; edge++)
            {
              int next = find_task (list, count, list[current].depends[edge]);

              if (next < 0 || state[next] == 2)
                continue;
              if (state[next] == 1)
                {
                  snprintf (error, error_capacity, "task_state: dependency cycle through task %d", list[next].id);
                  return -1;
                }
              state[next] = 1;
              stack[depth++] = next;
              advanced = 1;
              break;
            }
          if (!advanced)
            {
              state[current] = 2;
              depth--;
            }
        }
    }
  return 0;
}

/* Build the whole list from a replace array into scratch. Two passes:
   the first collects and checks ids (duplicates, range, shape), the
   second fills titles, statuses, and dependencies — with the ids of the
   whole list in scope, so a task may name a dependency declared after
   it. The finished graph must be acyclic. */
static int
build_replace (const cJSON *array, int *count_out, char *error, size_t error_capacity)
{
  const cJSON *item;
  int count = 0;
  int index;

  cJSON_ArrayForEach (item, array)
  {
    TaskEntry *task;
    int id;

    if (count == MAX_TASKS)
      {
        snprintf (error, error_capacity, "task_state: more than %d tasks", MAX_TASKS);
        return -1;
      }
    if (!cJSON_IsObject (item))
      {
        snprintf (error, error_capacity, "task_state: every task in replace must be an object");
        return -1;
      }
    if (parse_task_id (cJSON_GetObjectItemCaseSensitive (item, "id"), &id) < 0)
      {
        snprintf (error, error_capacity, "task_state: every task in replace needs an id from 1 to %d", TASK_ID_MAX);
        return -1;
      }
    if (find_task (scratch_list, count, id) >= 0)
      {
        snprintf (error, error_capacity, "task_state: duplicate task id %d", id);
        return -1;
      }
    task = &scratch_list[count];
    memset (task, 0, sizeof (*task));
    task->id = id;
    count++;
  }
  index = 0;
  cJSON_ArrayForEach (item, array)
  {
    TaskEntry *task = &scratch_list[index];
    const cJSON *field;

    if (parse_title (cJSON_GetObjectItemCaseSensitive (item, "title"), task, task->id, error, error_capacity) < 0)
      return -1;
    task->status = TASK_PENDING;
    field = cJSON_GetObjectItemCaseSensitive (item, "status");
    if (field != NULL)
      {
        char name[MAX_NAME];

        if (copy_json_string (field, name, sizeof (name)) < 0 || status_from_string (name, &task->status) < 0)
          {
            snprintf (error, error_capacity,
                      "task_state: task %d: status must be pending, in_progress, done, or failed", task->id);
            return -1;
          }
      }
    field = cJSON_GetObjectItemCaseSensitive (item, "depends");
    if (field != NULL && parse_depends (field, task, task->id, scratch_list, count, error, error_capacity) < 0)
      return -1;
    field = cJSON_GetObjectItemCaseSensitive (item, "notes");
    if (field != NULL && parse_notes (field, task, task->id, error, error_capacity) < 0)
      return -1;
    index++;
  }
  if (check_cycles (scratch_list, count, error, error_capacity) < 0)
    return -1;
  *count_out = count;
  return 0;
}

/* Apply an updates array to the scratch copy of the live list, in call
   order: a change on an existing id edits the fields it carries, and a
   change on a fresh id adds a task when it carries a title. Edges are
   checked against the list as it stands at each change, then the whole
   graph is re-checked for cycles before anything commits. */
static int
build_updates (const cJSON *array, int original_count, char *error, size_t error_capacity)
{
  const cJSON *item;
  int count = original_count;

  cJSON_ArrayForEach (item, array)
  {
    const cJSON *field;
    TaskEntry *task;
    int id;
    int index;
    int changes = 0;

    if (!cJSON_IsObject (item))
      {
        snprintf (error, error_capacity, "task_state: every update must be an object");
        return -1;
      }
    if (parse_task_id (cJSON_GetObjectItemCaseSensitive (item, "id"), &id) < 0)
      {
        snprintf (error, error_capacity, "task_state: every update needs an id from 1 to %d", TASK_ID_MAX);
        return -1;
      }
    index = find_task (scratch_list, count, id);
    if (index < 0)
      {
        if (cJSON_GetObjectItemCaseSensitive (item, "title") == NULL)
          {
            snprintf (error, error_capacity,
                      "task_state: update for task %d: no such task; give it a title to add it", id);
            return -1;
          }
        if (count == MAX_TASKS)
          {
            snprintf (error, error_capacity, "task_state: cannot add task %d: the list is full (%d tasks)", id,
                      MAX_TASKS);
            return -1;
          }
        index = count++;
        task = &scratch_list[index];
        memset (task, 0, sizeof (*task));
        task->id = id;
        task->status = TASK_PENDING;
      }
    task = &scratch_list[index];
    field = cJSON_GetObjectItemCaseSensitive (item, "title");
    if (field != NULL)
      {
        if (parse_title (field, task, id, error, error_capacity) < 0)
          return -1;
        changes++;
      }
    field = cJSON_GetObjectItemCaseSensitive (item, "status");
    if (field != NULL)
      {
        char name[MAX_NAME];

        if (copy_json_string (field, name, sizeof (name)) < 0 || status_from_string (name, &task->status) < 0)
          {
            snprintf (error, error_capacity,
                      "task_state: task %d: status must be pending, in_progress, done, or failed", id);
            return -1;
          }
        changes++;
      }
    field = cJSON_GetObjectItemCaseSensitive (item, "depends");
    if (field != NULL)
      {
        if (parse_depends (field, task, id, scratch_list, count, error, error_capacity) < 0)
          return -1;
        changes++;
      }
    field = cJSON_GetObjectItemCaseSensitive (item, "notes");
    if (field != NULL)
      {
        if (parse_notes (field, task, id, error, error_capacity) < 0)
          return -1;
        changes++;
      }
    if (changes == 0 && index < original_count)
      {
        snprintf (error, error_capacity, "task_state: update for task %d changes nothing", id);
        return -1;
      }
  }
  if (check_cycles (scratch_list, count, error, error_capacity) < 0)
    return -1;
  return count;
}

/* Whether an open task's dependencies are all settled: a done or failed
   task never renders as blocked, and a missing id counts as unmet so a
   corrupted list still renders honestly. */
static int
task_unmet_count (const TaskEntry *task)
{
  int unmet = 0;
  int edge;

  for (edge = 0; edge < task->dep_count; edge++)
    {
      int dep = find_task (task_list, task_count, task->depends[edge]);

      if (dep < 0 || task_list[dep].status != TASK_DONE)
        unmet++;
    }
  return unmet;
}

/* The pinned rendering without its header: one line per task with the
   status padded to a column, and the dependency facts the model cannot
   recall — open tasks with unfinished dependencies name the ids that
   hold them (failed ones marked), and the footer lists what is
   actionable now. */
static int
render_body (Buffer *buffer)
{
  int index;
  int done_count = 0;
  int failed_count = 0;
  int blocked_count = 0;
  int actionable_count = 0;
  int open_count;
  int position = 0;

  for (index = 0; index < task_count; index++)
    {
      TaskEntry *task = &task_list[index];
      char line[MAX_TASK_TITLE + MAX_TASK_DEPS * 20 + 64];
      int unmet;
      int edge;

      if (task->status == TASK_DONE)
        done_count++;
      else if (task->status == TASK_FAILED)
        failed_count++;
      unmet = task_unmet_count (task);
      position = snprintf (line, sizeof (line), "%d. %-*s %s", task->id, STATUS_COLUMN, status_names[task->status],
                           task->title);
      if (position < 0 || (size_t)position >= sizeof (line))
        return -1;
      if (unmet > 0 && task->status != TASK_DONE && task->status != TASK_FAILED)
        {
          int written;

          blocked_count++;
          written = snprintf (line + position, sizeof (line) - (size_t)position, " (blocked by:");
          if (written < 0 || (size_t)written >= sizeof (line) - (size_t)position)
            return -1;
          position += written;
          for (edge = 0; edge < task->dep_count; edge++)
            {
              int dep = find_task (task_list, task_count, task->depends[edge]);
              const char *failed_note;
              int unmet_id;

              if (dep >= 0 && task_list[dep].status == TASK_DONE)
                continue;
              unmet_id = task->depends[edge];
              failed_note = dep >= 0 && task_list[dep].status == TASK_FAILED ? " (failed)" : "";
              written = snprintf (line + position, sizeof (line) - (size_t)position, " %d%s%s", unmet_id, failed_note,
                                  unmet > 1 ? "," : "");
              if (written < 0 || (size_t)written >= sizeof (line) - (size_t)position)
                return -1;
              position += written;
              unmet--;
            }
          written = snprintf (line + position, sizeof (line) - (size_t)position, ")");
          if (written < 0 || (size_t)written >= sizeof (line) - (size_t)position)
            return -1;
          position += written;
        }
      if (buffer_append_string (buffer, line) < 0 || buffer_append_string (buffer, "\n") < 0)
        return -1;
      if (task->notes[0] != 0
          && (buffer_append_string (buffer, "      notes: ") < 0
              || buffer_append_string (buffer, task->notes) < 0 || buffer_append_string (buffer, "\n") < 0))
        return -1;
    }
  for (index = 0; index < task_count; index++)
    {
      TaskEntry *task = &task_list[index];

      if (task->status != TASK_DONE && task->status != TASK_FAILED && task_unmet_count (task) == 0)
        actionable_count++;
    }
  open_count = task_count - done_count - failed_count;
  if (open_count == 0)
    return buffer_append_formatted (buffer, "All tasks are settled: %d done, %d failed.\n", done_count, failed_count)
           < 0
             ? -1
             : 0;
  if (actionable_count > 0)
    {
      if (buffer_append_string (buffer, "Next actionable:") < 0)
        return -1;
      for (index = 0; index < task_count; index++)
        {
          TaskEntry *task = &task_list[index];

          if (task->status != TASK_DONE && task->status != TASK_FAILED && task_unmet_count (task) == 0
              && buffer_append_formatted (buffer, " %d", task->id) < 0)
            return -1;
        }
    }
  else if (buffer_append_string (buffer, "Next actionable: none - every open task is blocked") < 0)
    return -1;
  return buffer_append_formatted (buffer, " (%d tasks: %d done, %d failed, %d blocked)\n", task_count, done_count,
                                  failed_count, blocked_count) < 0
           ? -1
           : 0;
}

const char *
tasks_render_body (void)
{
  static char body[MAX_TASK_RENDER];
  Buffer buffer = { body, sizeof (body), 0 };

  if (task_count == 0)
    return NULL;
  body[0] = 0;
  if (render_body (&buffer) < 0)
    return NULL;
  return body;
}

const char *
tasks_render (void)
{
  static char text[MAX_TASK_RENDER];
  static const char header[] =
      "TASK STATE (maintained with the task_state tool; pinned into every request, "
      "so it survives context pruning across rounds. A task with unfinished "
      "dependencies is blocked until each one is done. Keep the list current: mark "
      "a task in_progress when you start it and done or failed only once evidence "
      "confirms it; send updates for each step, replace the list only when the plan "
      "itself changes):\n";
  Buffer buffer = { text, sizeof (text), 0 };

  if (task_count == 0)
    return NULL;
  if (buffer_append_string (&buffer, header) < 0 || render_body (&buffer) < 0)
    return NULL;
  return text;
}

const char *
tasks_state_json (void)
{
  static char json[MAX_TASK_JSON];
  Buffer buffer = { json, sizeof (json), 0 };
  int index;

  if (task_count == 0)
    return NULL;
  if (buffer_append_string (&buffer, "{\"tasks\":[") < 0)
    return NULL;
  for (index = 0; index < task_count; index++)
    {
      TaskEntry *task = &task_list[index];
      int edge;

      if (index != 0 && buffer_append_string (&buffer, ",") < 0)
        return NULL;
      if (buffer_append_formatted (&buffer, "{\"id\":%d,\"title\":\"", task->id) < 0
          || append_json_string_body (&buffer, task->title, strlen (task->title)) < 0
          || buffer_append_string (&buffer, "\",\"notes\":\"") < 0
          || append_json_string_body (&buffer, task->notes, strlen (task->notes)) < 0
          || buffer_append_string (&buffer, "\",\"status\":\"") < 0
          || buffer_append_string (&buffer, status_names[task->status]) < 0
          || buffer_append_string (&buffer, "\"") < 0)
        return NULL;
      if (task->dep_count > 0)
        {
          if (buffer_append_string (&buffer, ",\"depends\":[") < 0)
            return NULL;
          for (edge = 0; edge < task->dep_count; edge++)
            if (buffer_append_formatted (&buffer, "%s%d", edge != 0 ? "," : "", task->depends[edge]) < 0)
              return NULL;
          if (buffer_append_string (&buffer, "]") < 0)
            return NULL;
        }
      if (buffer_append_string (&buffer, "}") < 0)
        return NULL;
    }
  if (buffer_append_string (&buffer, "]}") < 0)
    return NULL;
  return json;
}

int
tasks_apply (const char *arguments, char *error, size_t error_capacity)
{
  static const char cleared_record[] = "{\"tasks\":[]}";
  cJSON *root;
  const cJSON *replace;
  const cJSON *updates;
  int count = 0;
  const char *body;

  error[0] = 0;
  root = cJSON_Parse (arguments);
  if (root == NULL || !cJSON_IsObject (root))
    {
      snprintf (error, error_capacity, "task_state: the arguments must be a JSON object");
      cJSON_Delete (root);
      return -1;
    }
  replace = cJSON_GetObjectItemCaseSensitive (root, "replace");
  updates = cJSON_GetObjectItemCaseSensitive (root, "updates");
  if (replace != NULL && updates != NULL)
    {
      snprintf (error, error_capacity,
                "task_state: provide either replace (the full task list) or updates (incremental changes), not both");
      cJSON_Delete (root);
      return -1;
    }
  if (replace == NULL && updates == NULL)
    {
      snprintf (error, error_capacity, "task_state: provide replace (the full task list) or updates (incremental changes)");
      cJSON_Delete (root);
      return -1;
    }
  if (replace != NULL)
    {
      if (!cJSON_IsArray (replace))
        {
          snprintf (error, error_capacity, "task_state: replace must be an array of task objects");
          cJSON_Delete (root);
          return -1;
        }
      if (build_replace (replace, &count, error, error_capacity) < 0)
        {
          cJSON_Delete (root);
          return -1;
        }
    }
  else
    {
      if (!cJSON_IsArray (updates))
        {
          snprintf (error, error_capacity, "task_state: updates must be an array of change objects");
          cJSON_Delete (root);
          return -1;
        }
      if (cJSON_GetArraySize (updates) == 0)
        {
          snprintf (error, error_capacity, "task_state: updates is empty");
          cJSON_Delete (root);
          return -1;
        }
      memcpy (scratch_list, task_list, (size_t)task_count * sizeof (task_list[0]));
      count = build_updates (updates, task_count, error, error_capacity);
      if (count < 0)
        {
          cJSON_Delete (root);
          return -1;
        }
    }
  cJSON_Delete (root);

  /* Commit: the scratch list was the only thing a failed path above
     could touch, so by here the change is whole. */
  memcpy (task_list, scratch_list, (size_t)count * sizeof (task_list[0]));
  task_count = count;
  if (task_count == 0)
    {
      print_formatted ("[Task state cleared]\n");
      session_log_tasks (cleared_record);
      return 0;
    }
  print_formatted ("[Task state updated]:\n");
  body = tasks_render_body ();
  if (body != NULL)
    print_data_line (body, strlen (body));
  session_log_tasks (tasks_state_json ());
  return 0;
}

int
tasks_active (void)
{
  return task_count != 0;
}

int
tasks_count (void)
{
  return task_count;
}

/* Steering support for the auto-steer ladder: the count of tasks
   neither done nor failed, so a nudge can cite how much of the
   plan's work is still pending. */
int
tasks_open_count (void)
{
  int index;
  int unfinished = 0;

  for (index = 0; index < task_count; index++)
    if (task_list[index].status != TASK_DONE && task_list[index].status != TASK_FAILED)
      unfinished++;
  return unfinished;
}

/* The first actionable task's title - open with its dependencies
   settled - so a nudge can name the next concrete step. NULL when
   no open task is actionable. */
const char *
tasks_next_title (void)
{
  int index;

  for (index = 0; index < task_count; index++)
    {
      TaskEntry *task = &task_list[index];

      if (task->status != TASK_DONE && task->status != TASK_FAILED
          && task_unmet_count (task) == 0)
        return task->title;
    }
  return NULL;
}

void
tasks_clear (void)
{
  task_count = 0;
}

int
tasks_restore (const char *text)
{
  char error[MAX_LINE];
  cJSON *root;
  const cJSON *array;
  int count = 0;

  root = cJSON_Parse (text);
  if (root == NULL || !cJSON_IsObject (root))
    {
      cJSON_Delete (root);
      return -1;
    }
  array = cJSON_GetObjectItemCaseSensitive (root, "tasks");
  if (!cJSON_IsArray (array))
    {
      cJSON_Delete (root);
      return -1;
    }
  if (build_replace (array, &count, error, sizeof (error)) < 0)
    {
      cJSON_Delete (root);
      return -1;
    }
  /* build_replace validated into scratch_list: commit it the same way a
     live replace does, silently — a transcript can hold one record per
     round, and the latest record is the state; the replay summary in
     msg.c reports the final list once. */
  memcpy (task_list, scratch_list, (size_t)count * sizeof (task_list[0]));
  task_count = count;
  cJSON_Delete (root);
  return 0;
}
