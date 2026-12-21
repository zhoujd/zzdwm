/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The conversation store: the bounded message window (MAX_MESSAGES) plus
   the summary, the read ledger, the legacy plan, and the structured task
   state pinned into every request, the context-compaction machinery, and
   the usage counters. Producers outside the module go through
   msg_add/msg_add_text, with the file tools recording reads through
   msg_note_read; ai.c reads the window via msg_count and msg_at, and
   steers the pinned summary through msg_compact while the task_state
   tool drives the task state through tasks.c. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "def.h"
#include "msg.h"
#include "session.h"
#include "state.h"
#include "tasks.h"
#include "util.h"
#include "tool.h"
#include "json.h"
#include "transport.h"

#define MAX_MESSAGES 24
#define MAX_SUMMARY_REQUEST (192 * 1024)
#define COMPACTION_MIN_ROUNDS 4

static Message messages[MAX_MESSAGES];
static size_t message_count;
/* Only transcripts saved before the structured task state exist: the
   retired plan tool's checklist, restored read-only so an old session
   keeps its context; a task_state replace supersedes it. */
static char current_plan[MAX_PLAN];
static int plan_active;
static const char plan_header[] = "CURRENT TASK PLAN (recorded with the retired plan tool; read-only "
                                  "here - supersede it with a task_state replace when the approach "
                                  "changes):\n";
static char context_summary[MAX_SUMMARY];
static int summary_active;
/* The session's standing request, pinned like the ledger: a fold that
   loses the task statement leaves the model to invent one from ambient
   context, and the run drifts on a task nobody set. The newest prompt
   through the funnel owns the pin - steering notes and notices redirect
   the current work without redefining it. */
static char pinned_task[MAX_SUMMARY];
static int task_pin_active;
/* Length of the untruncated prefix when the pin capped the prompt: the
   window's full copy matches its truncated pin on exactly this many bytes,
   so the builder can still tell "the standing request still rides the
   window" from "a fold dropped it" and skip the redundant restatement. */
static size_t task_pin_prefix;
static long compaction_round = -COMPACTION_MIN_ROUNDS;
static int compaction_count;
/* Round of the last automatic window loss - a fold that succeeded or a
   plain drop, live turns only; a manual /compact folds on purpose and
   counts as pacing, not loss. A second loss inside the quiet rounds the
   rate limit promises means the folds buy no headroom: the run is on a
   treadmill. Visibility only - this never throttles or widens anything. */
static long window_loss_round = -1;
static int treadmill_pending;
static int treadmill_sent;
static const char summary_header[] = "CONVERSATION SUMMARY (context compacted from earlier messages of "
                                     "this session; treat it as reliable):\n";
static const char task_header[] = "STANDING REQUEST (the user's newest prompt, pinned so "
                                  "context compaction cannot lose it; work already done on it is recorded "
                                  "in the conversation, mid-run steering redirects it, and the next prompt "
                                  "replaces it):\n";
static const char summarize_prompt[] =
    "You maintain the running summary of an AI coding agent's session. Fold the appended "
    "conversation fragments into the existing summary. The fragments are past turns that "
    "already happened: report on them, never continue them, and never emit tool calls or "
    "JSON. Keep the task goal, decisions made, files touched, commands with their outcomes, "
    "and open threads; drop settled detail. Reply with only the updated summary, plain text.";
/* The one-shot treadmill notice, delivered by the request builder as a
   pinned block behind the summary and ledger it names - never as a
   window message: the window is full by definition when the latch
   trips, so a message-slot delivery would itself evict a live turn to
   announce that turns are being lost. */
static const char treadmill_notice[] =
    "SYSTEM NOTICE: the message window overflowed again only a few rounds after "
    "the last compaction, so the folds are freeing context that the next rounds "
    "immediately refill - early task context is being lost on a treadmill. Rely "
    "on the pinned summary and read ledger for what was already seen, keep tool "
    "output small, and read files in narrow ranges instead of whole files.";

/* The read ledger: one entry per successful read_file and list_dir, plus
   the workspace files a read-shaped terminal command named, the
   mechanical memory of what was already returned. Every pinned channel
   the model had before - summary, plan, task state - is opt-in; this one
   is recorded by the dispatcher, so a compacted model re-reads its plan,
   not its inputs. Compaction cannot touch it by construction: the block
   is synthesized per request and never stored in messages[]. */
#define MAX_LEDGER 48
#define MAX_LEDGER_BYTES 4096

typedef struct
{
  char path[MAX_PATH];
  long offset;
  long limit;
  int is_dir;
  char command[MAX_LEDGER_CMD];
} ReadEntry;

/* One entry of the patch worklog: the path a search_replace call touched, how
   many hunks landed, and the first hunk's opening change line, so a
   post-fold round knows its own edits without the diff compaction just
   folded away. */
typedef struct
{
  char path[MAX_PATH];
  size_t hunks;
  char first[MAX_LEDGER_CMD];
} PatchEntry;

static ReadEntry read_ledger[MAX_LEDGER];
static size_t ledger_count;
/* Running size of the rendered entries plus their separators, so the
   eviction in ledger_append can hold the pinned block to its byte cap. */
static size_t ledger_bytes;
static const char ledger_header[] = "[read this session] ";
static const char ledger_tail[] = ". Do not read these again; earlier reads are folded into the summary.";
static PatchEntry patch_ledger[MAX_LEDGER];
static size_t patch_count;
/* Rendered size of the worklog entries plus separators, holding the
   pinned block to the same byte cap as the read ledger. */
static size_t patch_bytes;
static const char patch_header[] = "[patches applied this session] ";
static const char patch_tail[] =
    ". Do not re-read these files to learn your own changes; the last state you saw in them "
    "is already your own.";
/* The one-line directive that rides the window right after a fold points
   the model at the ledger instead of the files it just lost. */
static const char compaction_directive[] =
    "SYSTEM NOTICE: earlier conversation was compacted into the running summary. The "
    "[read this session] ledger pinned into every request is authoritative: do not re-read "
    "the files it lists - re-orient from the summary and the pinned task state, then "
    "continue the task.";
static long total_prompt_tokens;
static long total_completion_tokens;
static long last_prompt_tokens;
static long response_rounds;

/* The model name used for the internal summarize request, kept in sync
   with ai.c's configured or switched model. */
static char msg_model[MAX_MODEL];

void
msg_set_model (const char *name)
{
  snprintf (msg_model, sizeof (msg_model), "%s", name);
}

/* The current model name, for one-shot requests built outside the main
   request path (the Lisp ai-complete host). */
const char *
msg_model_name (void)
{
  return msg_model;
}

/* Quote the undecodable bytes of one stored session line so a transcript
   saved before the UTF-8 gate re-enters the conversation as decodable
   JSON. The line already parsed as cJSON, so every byte above 0x7F sits
   inside a string value, where an escaped backslash keeps both the JSON
   structure and the \xNN notation the live encoder would have written.
   Returns 0 with the quoted line and its length, or -1 when the growth
   does not fit, which the caller treats like a torn line. */
static int
quote_undecodable_bytes (const char *line, size_t length, char *output, size_t capacity, size_t *quoted_length)
{
  static const char digits[] = "0123456789abcdef";
  size_t position = 0;
  size_t index = 0;

  while (index < length)
    {
      unsigned char byte = (unsigned char)line[index];
      size_t sequence = byte < 0x80 ? 1 : utf8_sequence_length (line + index, length - index);

      if (sequence != 0)
        {
          /* The +1 keeps room for the terminator behind the last copy. */
          if (position + sequence + 1 > capacity)
            return -1;
          memcpy (output + position, line + index, sequence);
          position += sequence;
          index += sequence;
        }
      else
        {
          if (position + 5 + 1 > capacity)
            return -1;
          output[position++] = '\\';
          output[position++] = '\\';
          output[position++] = 'x';
          output[position++] = digits[byte >> 4];
          output[position++] = digits[byte & 15];
          index++;
        }
    }
  output[position] = 0;
  *quoted_length = position;
  return 0;
}

/* Index range of the oldest prunable message unit: system messages stay,
   the last user message stays (the endpoint rejects a conversation without
   any user message, HTTP 400), and an assistant tool call is taken together
   with its tool replies so no reply is left orphaned. Returns 0 when
   nothing can be dropped. */
/* One automatic window loss: a fold that succeeded or a plain drop,
   live turns only - replays re-add stored history and a manual /compact
   never passes through here. A loss landing inside the quiet rounds the
   compaction rate limit promises means the window is being lost faster
   than the folds free it, so the notice is latched for the request
   builder to deliver pinned - at most once per session. */
static void
note_window_loss (void)
{
  if (session_replaying ())
    return;
  if (window_loss_round >= 0
      && response_rounds - window_loss_round < COMPACTION_MIN_ROUNDS)
    {
      if (!treadmill_sent)
        treadmill_pending = 1;
    }
  else
    window_loss_round = response_rounds;
}

static int
oldest_drop_range (size_t *start_out, size_t *end_out)
{
  size_t index;
  size_t user_count = 0;

  for (index = 0; index < message_count; index++)
    if (messages[index].role == ROLE_USER)
      user_count++;
  for (index = 0; index < message_count; index++)
    {
      MsgRole role = messages[index].role;
      size_t end = index + 1;

      if (role == ROLE_SYSTEM || (role == ROLE_USER && user_count == 1))
        continue;
      if (role == ROLE_ASSISTANT_TOOLS)
        while (end < message_count && messages[end].role == ROLE_TOOL)
          end++;
      *start_out = index;
      *end_out = end;
      return 1;
    }
  return 0;
}

void
msg_drop_oldest (void)
{
  size_t start;
  size_t end;

  if (!oldest_drop_range (&start, &end))
    return;
  note_window_loss ();
  memmove (messages + start, messages + end, (message_count - end) * sizeof (messages[0]));
  message_count -= end - start;
  /* The drop can fire right after raw mid-line output, like a job_status
     log tail; status markers start on their own line. */
  print_line_break ();
  print_formatted ("[context] Dropped the oldest non-system message.\n");
}

/* Compaction rewrote history, so the transcript is rebuilt from the live
   conversation: --continue then resumes the compacted session instead of
   resurrecting the pruned bloat. */
static void
session_rewrite_compacted (void)
{
  size_t index;

  if (!session_rewrite_begin ())
    return;
  /* The pin rides ahead of the summary: the rewrite drops the window's
     whole pre-fold history, so the _task line restates the standing
     request where a --continue recovers it from. */
  if (task_pin_active && session_log_task (pinned_task) < 0)
    return;
  if (summary_active && session_log_summary (context_summary) < 0)
    return;
  if (plan_active)
    session_log_plan (current_plan);
  if (tasks_active ())
    session_log_tasks (tasks_state_json ());
  for (index = 0; index < ledger_count; index++)
    session_log_read (read_ledger[index].path, read_ledger[index].offset, read_ledger[index].limit,
                      read_ledger[index].is_dir,
                      read_ledger[index].command[0] != 0 ? read_ledger[index].command : NULL);
  for (index = 0; index < patch_count; index++)
    session_log_patch (patch_ledger[index].path, patch_ledger[index].hunks,
                       patch_ledger[index].first[0] != 0 ? patch_ledger[index].first : NULL);
  /* The journal re-logs after the worklog: every entry still held is a
     _undo record the rewritten transcript replays, while the entries the
     live /undo popped are gone from both, so a --continue after the fold
     rebuilds the stack the compacted run actually has. */
  tool_undo_relog ();
  for (index = 0; index < message_count; index++)
    if (messages[index].role != ROLE_SYSTEM)
      session_write_line (messages[index].json, messages[index].length);
}

int
msg_add (const char *json, size_t length, MsgRole role)
{
  /* Pruning would delete the oldest turn outright; try to fold it into the
     pinned summary first so the task thread survives the window. Failure
     falls through to the plain drop below — compaction must never cost the
     session. Rate-limited: one summarize attempt per few rounds, success or
     not, so a failing endpoint is not re-queried on every later message. */
  if (message_count == MAX_MESSAGES && !session_replaying ()
      && response_rounds - compaction_round >= COMPACTION_MIN_ROUNDS)
    {
      size_t start;
      size_t end;

      if (oldest_drop_range (&start, &end))
        {
          int folded;

          compaction_round = response_rounds;
          folded = msg_compact (start, end);
          /* A successful fold is a loss too: the window overflowed and
             the summary just paid for it. Recurrence is measured from
             the loss, not from the quiet rounds the rate limit adds. */
          if (folded > 0)
            note_window_loss ();
        }
    }
  while (message_count == MAX_MESSAGES || length > MESSAGE_SIZE)
    {
      size_t old_count = message_count;
      msg_drop_oldest ();
      if (old_count == message_count)
        return -1;
    }
  memcpy (messages[message_count].json, json, length);
  messages[message_count].length = length;
  messages[message_count].role = role;
  message_count++;
  if (role != ROLE_SYSTEM && !session_replaying ())
    session_write_line (json, length);
  return 0;
}

int
msg_add_text (const char *role, const char *content, int system)
{
  char json[MESSAGE_SIZE];
  Buffer buffer = { json, sizeof (json), 0 };

  if (buffer_append_formatted (&buffer, "{\"role\":") < 0 || append_json_text (&buffer, role) < 0
      || buffer_append_string (&buffer, ",\"content\":") < 0 || append_json_text (&buffer, content) < 0
      || buffer_append_string (&buffer, "}") < 0)
    return -1;
  return msg_add (json, buffer.length, system ? ROLE_SYSTEM : ROLE_USER);
}

/* Pin the session's standing request so the request builder can carry
   it outside messages[] across compaction. Each prompt through the
   funnel replaces the pin - the standing request is the newest prompt,
   and a pin stuck on the session's first one restates a stale ask once
   the user has moved on. Steering never re-pins: a mid-run note
   redirects the current task, it does not redefine it. A replacement
   logs a _task transcript line so --continue resumes the newest
   standing request; replay itself never logs. The pin caps at the
   summary's budget - it rides every request, and a prompt swollen by
   attachments is better half-pinned than never sent. */
int
msg_pin_task (const char *text)
{
  size_t length;

  if (text == NULL || text[0] == 0)
    return 0;
  length = strlen (text);
  if (length < sizeof (pinned_task))
    {
      if (task_pin_active && task_pin_prefix == length
          && strncmp (pinned_task, text, length) == 0)
        return 0;
      memcpy (pinned_task, text, length + 1);
      task_pin_prefix = length;
    }
  else
    {
      length = sizeof (pinned_task) - strlen ("\n[task truncated]") - 1;
      if (task_pin_active && task_pin_prefix == length
          && strncmp (pinned_task, text, length) == 0)
        return 0;
      memcpy (pinned_task, text, length);
      memcpy (pinned_task + length, "\n[task truncated]", strlen ("\n[task truncated]") + 1);
      task_pin_prefix = length;
    }
  task_pin_active = 1;
  if (!session_replaying () && session_log_task (pinned_task) < 0)
    return -1;
  return 0;
}

/* One ledger entry rendered for the pinned block: the path plus the range
   as the model asked for it (the tool reply already carried what came
   back). A plain read is "full"; directories list without a range; a
   command read shows the command that named the path. */
static size_t
format_ledger_entry (const ReadEntry *entry, char *buffer, size_t capacity)
{
  if (entry->command[0] != 0)
    return (size_t) snprintf (buffer, capacity, "%s (cmd: %s)", entry->path, entry->command);
  if (entry->is_dir)
    return (size_t) snprintf (buffer, capacity, "%s (dir)", entry->path);
  if (entry->offset <= 1 && entry->limit == 0)
    return (size_t) snprintf (buffer, capacity, "%s (full)", entry->path);
  if (entry->offset <= 1)
    return (size_t) snprintf (buffer, capacity, "%s (lines 1-%ld)", entry->path, entry->limit);
  if (entry->limit == 0)
    return (size_t) snprintf (buffer, capacity, "%s (from line %ld)", entry->path, entry->offset);
  return (size_t) snprintf (buffer, capacity, "%s (offset %ld, limit %ld)", entry->path, entry->offset,
                            entry->limit);
}

/* One worklog entry rendered for the pinned block and the fold request:
   the path, the hunk count, and the first hunk's opening change line. */
static size_t
format_patch_entry (const PatchEntry *entry, char *buffer, size_t capacity)
{
  if (entry->first[0] != 0)
    return (size_t) snprintf (buffer, capacity, "%s (%zu hunk%s, first: %s)", entry->path,
                              entry->hunks, entry->hunks == 1 ? "" : "s", entry->first);
  return (size_t) snprintf (buffer, capacity, "%s (%zu hunk%s)", entry->path, entry->hunks,
                            entry->hunks == 1 ? "" : "s");
}

/* Append one applied-patch entry under the same caps as the read ledger,
   evicting the oldest when either fills, so a long editing session cannot
   grow the pinned block without bound. `first` is truncated before the
   dedup check so a re-applied patch matches its stored form, and a
   joined path list too long for the entry's path field truncates the
   same way instead of dropping the patch - the stored, logged, and
   replayed forms stay one string;
   `log` writes the transcript record for live patches, while replayed
   entries restore without logging. */
static void
patch_append (const char *path, size_t hunks, const char *first, int log)
{
  char text[MAX_PATH + MAX_LEDGER_CMD + 96];
  char stored[MAX_LEDGER_CMD];
  char path_text[MAX_PATH];

  if (path[0] == 0)
    return;
  /* A multi-file patch joins every path it touched into one list; a list
     too long for the path field keeps a truncated form with an ellipsis
     rather than vanishing, so the widest patch lands exactly when a fold
     makes the pin matter. */
  if (strlen (path) < sizeof (path_text))
    snprintf (path_text, sizeof (path_text), "%s", path);
  else
    snprintf (path_text, sizeof (path_text), "%.380s...", path);
  if (first != NULL && first[0] != 0)
    {
      if (strlen (first) < sizeof (stored))
        snprintf (stored, sizeof (stored), "%s", first);
      else
        snprintf (stored, sizeof (stored), "%.60s...", first);
    }
  else
    stored[0] = 0;
  /* A repeat of the immediately previous entry is a re-applied patch, not
     new history, so it is skipped. */
  if (patch_count != 0)
    {
      const PatchEntry *last = &patch_ledger[patch_count - 1];

      if (last->hunks == hunks && strcmp (last->path, path_text) == 0
          && strcmp (last->first, stored) == 0)
        return;
    }
  /* Make room before the write, the same order ledger_append keeps: a
     full ledger storing its next entry writes one entry past the array. */
  if (patch_count == MAX_LEDGER)
    {
      patch_bytes -= format_patch_entry (&patch_ledger[0], text, sizeof (text)) + 2;
      memmove (patch_ledger, patch_ledger + 1, (MAX_LEDGER - 1) * sizeof (patch_ledger[0]));
      patch_count--;
    }
  strcpy (patch_ledger[patch_count].path, path_text);
  patch_ledger[patch_count].hunks = hunks;
  strcpy (patch_ledger[patch_count].first, stored);
  patch_count++;
  patch_bytes += format_patch_entry (&patch_ledger[patch_count - 1], text, sizeof (text)) + 2;
  while (patch_count > MAX_LEDGER || patch_bytes > MAX_LEDGER_BYTES)
    {
      patch_bytes -= format_patch_entry (&patch_ledger[0], text, sizeof (text)) + 2;
      memmove (patch_ledger, patch_ledger + 1, (patch_count - 1) * sizeof (patch_ledger[0]));
      patch_count--;
    }
  if (log)
    session_log_patch (path_text, hunks, stored);
}

/* Record one successfully applied patch: the dispatcher's entry point, so
   the worklog stays a ledger outside messages[] - machinery, not summary
   discipline, carries the edit history across a fold. */
void
msg_note_patch (const char *path, size_t hunks, const char *first)
{
  patch_append (path, hunks, first, 1);
}

/* Withdraw the newest worklog entry matching a patch the undo journal
   reverted, so the pinned "[patches applied this session]" block stops
   claiming an edit that is no longer the model's. `path` and `first`
   are truncated exactly as patch_append truncates before the
   newest-first match, so a journal entry meets its stored form, and
   the rendered bytes leave the running total the way they entered it. */
static void
patch_forget (const char *path, size_t hunks, const char *first)
{
  char text[MAX_PATH + MAX_LEDGER_CMD + 96];
  char stored[MAX_LEDGER_CMD];
  char path_text[MAX_PATH];
  size_t index = patch_count;

  if (path == NULL || path[0] == 0)
    return;
  if (strlen (path) < sizeof (path_text))
    snprintf (path_text, sizeof (path_text), "%s", path);
  else
    snprintf (path_text, sizeof (path_text), "%.380s...", path);
  if (first != NULL && first[0] != 0)
    {
      if (strlen (first) < sizeof (stored))
        snprintf (stored, sizeof (stored), "%s", first);
      else
        snprintf (stored, sizeof (stored), "%.60s...", first);
    }
  else
    stored[0] = 0;
  while (index > 0)
    {
      index--;
      if (patch_ledger[index].hunks == hunks && strcmp (patch_ledger[index].path, path_text) == 0
          && strcmp (patch_ledger[index].first, stored) == 0)
        {
          patch_bytes -= format_patch_entry (&patch_ledger[index], text, sizeof (text)) + 2;
          memmove (&patch_ledger[index], &patch_ledger[index + 1],
                   (patch_count - index - 1) * sizeof (patch_ledger[0]));
          patch_count--;
          return;
        }
    }
}

/* Record one applied patch for the undo journal's session record: the
   patch text verbatim plus the touched path list, hunk count, and first
   change line, so --continue rebuilds the undo stack exactly as it was
   live. The record escapes once for its own JSON and again inside the
   transcript line, the two steps session_log_patch takes; a record too
   wide to escape twice skips rather than truncating the text a later
   replay would re-apply. The touched list reaches the journal's full
   4*PATH_MAX, so the record carries it escaped at that width and the
   line doubles the whole record — the sizes undo_restore's replay
   buffer mirrors. */
void
msg_note_undo (const char *patch, const char *touched, size_t hunks, const char *first)
{
  static char line[4 * MAX_PATCH + 16 * PATH_MAX + 2 * MAX_LEDGER_CMD + 320];
  static char record[2 * MAX_PATCH + 8 * PATH_MAX + MAX_LEDGER_CMD + 192];
  Buffer inner = { record, sizeof (record), 0 };
  Buffer buffer = { line, sizeof (line), 0 };

  if (session_replaying ())
    return;
  if (patch == NULL || patch[0] == 0 || touched == NULL || touched[0] == 0)
    return;
  if (buffer_append_formatted (&inner, "{\"patch\":") < 0 || append_json_text (&inner, patch) < 0
      || buffer_append_formatted (&inner, ",\"touched\":") < 0
      || append_json_text (&inner, touched) < 0
      || buffer_append_formatted (&inner, ",\"hunks\":%zu", hunks) < 0)
    return;
  if (first != NULL && first[0] != 0
      && (buffer_append_string (&inner, ",\"first\":") < 0 || append_json_text (&inner, first) < 0))
    return;
  if (buffer_append_string (&inner, "}") < 0)
    return;
  if (buffer_append_formatted (&buffer, "{\"role\":\"_undo\",\"content\":") < 0
      || append_json_text (&buffer, record) < 0 || buffer_append_string (&buffer, "}") < 0)
    return;
  session_write_line (line, buffer.length);
}

/* Withdraw the newest journal record that /undo just reverted: the
   transcript's _undopop line, mirroring msg_note_undo above, while the
   reverted patch leaves the pinned worklog so the block stops claiming
   an edit the journal has put back. */
void
msg_note_undo_pop (const char *touched, size_t hunks, const char *first)
{
  static char line[16 * PATH_MAX + 2 * MAX_LEDGER_CMD + 320];
  char record[8 * PATH_MAX + MAX_LEDGER_CMD + 192];
  Buffer inner = { record, sizeof (record), 0 };
  Buffer buffer = { line, sizeof (line), 0 };

  if (session_replaying ())
    return;
  patch_forget (touched, hunks, first);
  if (touched == NULL || touched[0] == 0)
    return;
  if (buffer_append_formatted (&inner, "{\"touched\":") < 0
      || append_json_text (&inner, touched) < 0
      || buffer_append_formatted (&inner, ",\"hunks\":%zu", hunks) < 0)
    return;
  if (first != NULL && first[0] != 0
      && (buffer_append_string (&inner, ",\"first\":") < 0 || append_json_text (&inner, first) < 0))
    return;
  if (buffer_append_string (&inner, "}") < 0)
    return;
  if (buffer_append_formatted (&buffer, "{\"role\":\"_undopop\",\"content\":") < 0
      || append_json_text (&buffer, record) < 0 || buffer_append_string (&buffer, "}") < 0)
    return;
  session_write_line (line, buffer.length);
}

/* Append one entry, evicting the oldest until both caps hold: the newest
   MAX_LEDGER entries and roughly MAX_LEDGER_BYTES of rendered text. A
   repeat of the immediately previous entry - a retried call, not new
   information - is skipped. `command` names a read-shaped terminal
   segment for a command entry, NULL for a file-tool read. `log` writes
   the transcript line for live reads; replayed entries restore without
   logging. */
static void
ledger_append (const char *path, long offset, long limit, int is_dir, const char *command, int log)
{
  char text[MAX_PATH + 96];
  char stored[MAX_LEDGER_CMD];

  if (path[0] == 0 || strlen (path) >= sizeof (read_ledger[0].path))
    return;
  if (offset < 1)
    offset = 1;
  if (limit < 0)
    limit = 0;
  /* Truncate once, before the dedup check and the log line, so a re-run
     of the same long command matches its stored form and the transcript
     record round-trips exactly. */
  if (command != NULL && command[0] != 0)
    {
      if (strlen (command) < sizeof (stored))
        snprintf (stored, sizeof (stored), "%s", command);
      else
        snprintf (stored, sizeof (stored), "%.60s...", command);
    }
  else
    stored[0] = 0;
  if (ledger_count != 0)
    {
      const ReadEntry *last = &read_ledger[ledger_count - 1];

      if (last->is_dir == is_dir && last->offset == offset && last->limit == limit
          && strcmp (last->path, path) == 0 && strcmp (last->command, stored) == 0)
        return;
    }
  /* Make room before the write, the same order msg_add keeps for
     messages: a full ledger storing its next entry at
     read_ledger[MAX_LEDGER] writes one entry past the array, over
     whatever .bss follows it. */
  if (ledger_count == MAX_LEDGER)
    {
      ledger_bytes -= format_ledger_entry (&read_ledger[0], text, sizeof (text)) + 2;
      memmove (read_ledger, read_ledger + 1, (MAX_LEDGER - 1) * sizeof (read_ledger[0]));
      ledger_count--;
    }
  strcpy (read_ledger[ledger_count].path, path);
  read_ledger[ledger_count].offset = offset;
  read_ledger[ledger_count].limit = limit;
  read_ledger[ledger_count].is_dir = is_dir;
  strcpy (read_ledger[ledger_count].command, stored);
  ledger_count++;
  ledger_bytes += format_ledger_entry (&read_ledger[ledger_count - 1], text, sizeof (text)) + 2;
  while (ledger_count > MAX_LEDGER || ledger_bytes > MAX_LEDGER_BYTES)
    {
      ledger_bytes -= format_ledger_entry (&read_ledger[0], text, sizeof (text)) + 2;
      memmove (read_ledger, read_ledger + 1, (ledger_count - 1) * sizeof (read_ledger[0]));
      ledger_count--;
    }
  if (log)
    session_log_read (path, offset, limit, is_dir, stored[0] != 0 ? stored : NULL);
}

/* Restore one _read transcript line into the ledger; the content is the
   entry's fields as a JSON object text. Returns 0, or -1 for a malformed
   record the resume then counts as skipped. */
static int
ledger_restore (const char *record)
{
  cJSON *entry = cJSON_Parse (record);
  const cJSON *path;
  const cJSON *offset;
  const cJSON *limit;
  const cJSON *dir;
  const cJSON *command;
  char path_text[MAX_PATH];
  char command_text[MAX_LEDGER_CMD];
  int ok;

  if (entry == NULL)
    return -1;
  path = cJSON_GetObjectItemCaseSensitive (entry, "path");
  offset = cJSON_GetObjectItemCaseSensitive (entry, "offset");
  limit = cJSON_GetObjectItemCaseSensitive (entry, "limit");
  dir = cJSON_GetObjectItemCaseSensitive (entry, "dir");
  /* "cmd" marks a read-shaped terminal command; its absence is a
     file-tool read from before the field existed. */
  command = cJSON_GetObjectItemCaseSensitive (entry, "cmd");
  ok = copy_json_string (path, path_text, sizeof (path_text)) == 0 && cJSON_IsNumber (offset)
       && cJSON_IsNumber (limit) && cJSON_IsNumber (dir);
  if (ok)
    {
      if (command == NULL)
        command_text[0] = 0;
      else if (copy_json_string (command, command_text, sizeof (command_text)) != 0)
        ok = 0;
    }
  if (ok)
    ledger_append (path_text, (long)offset->valuedouble, (long)limit->valuedouble,
                   dir->valuedouble != 0, command_text[0] != 0 ? command_text : NULL, 0);
  cJSON_Delete (entry);
  return ok ? 0 : -1;
}

/* Replay one session-recorded patch entry: the record is a pointer
   (path, hunk count, first changed line), never the diff, so the
   restored worklog matches what the live patch logged; a record
   without "first" restores an entry without it. */
static int
patch_restore (const char *record)
{
  cJSON *entry = cJSON_Parse (record);
  const cJSON *path;
  const cJSON *hunks;
  const cJSON *first;
  char path_text[MAX_PATH];
  char first_text[MAX_LEDGER_CMD];
  int ok;

  if (entry == NULL)
    return -1;
  path = cJSON_GetObjectItemCaseSensitive (entry, "path");
  hunks = cJSON_GetObjectItemCaseSensitive (entry, "hunks");
  first = cJSON_GetObjectItemCaseSensitive (entry, "first");
  ok = copy_json_string (path, path_text, sizeof (path_text)) == 0 && cJSON_IsNumber (hunks);
  if (ok)
    {
      first_text[0] = 0;
      if (first != NULL && copy_json_string (first, first_text, sizeof (first_text)) != 0)
        ok = 0;
    }
  if (ok)
    patch_append (path_text, (size_t)hunks->valuedouble, first_text[0] != 0 ? first_text : NULL, 0);
  cJSON_Delete (entry);
  return ok ? 0 : -1;
}

/* Replay one _undo session record into the journal: the patch text
   verbatim plus the touched list, hunk count, and first change line, so
   --continue rebuilds the undo stack exactly as it was live. The record
   is JSON inside JSON — the patch text is arbitrary bytes that escaped
   once for its own record and again for the transcript line — so the
   replay arm unescapes the content and the parse here reads the inner
   object; a record without "first" restores an entry without it, the
   tolerance patch_restore has. The patch-sized text lands in statics
   rather than a 36 KiB stack frame, the session_log_tasks precedent. */
static int
undo_restore (const char *record)
{
  static char patch_text[MAX_PATCH + 1];
  static char touched_text[4 * PATH_MAX];
  static char first_text[MAX_LEDGER_CMD];
  cJSON *entry = cJSON_Parse (record);
  const cJSON *patch;
  const cJSON *touched;
  const cJSON *hunks;
  const cJSON *first;
  int ok;

  if (entry == NULL)
    return -1;
  patch = cJSON_GetObjectItemCaseSensitive (entry, "patch");
  touched = cJSON_GetObjectItemCaseSensitive (entry, "touched");
  hunks = cJSON_GetObjectItemCaseSensitive (entry, "hunks");
  first = cJSON_GetObjectItemCaseSensitive (entry, "first");
  ok = copy_json_string (patch, patch_text, sizeof (patch_text)) == 0
       && copy_json_string (touched, touched_text, sizeof (touched_text)) == 0 && cJSON_IsNumber (hunks);
  if (ok)
    {
      first_text[0] = 0;
      if (first != NULL && copy_json_string (first, first_text, sizeof (first_text)) != 0)
        ok = 0;
    }
  if (ok
      && tool_undo_restore (patch_text, touched_text, first_text[0] != 0 ? first_text : NULL,
                            (size_t)hunks->valuedouble) < 0)
    ok = 0;
  cJSON_Delete (entry);
  return ok ? 0 : -1;
}

/* Replay one _undopop record: the newest journal entry matching the
   popped patch leaves the stack, and the worklog entry the live pop
   withdrew leaves with it — patch_forget, the same correction
   msg_note_undo_pop made live — so a resumed session's worklog and
   /undo list both match what the live one held. */
static int
undo_restore_pop (const char *record)
{
  cJSON *entry = cJSON_Parse (record);
  const cJSON *touched;
  const cJSON *hunks;
  const cJSON *first;
  char touched_text[4 * PATH_MAX];
  char first_text[MAX_LEDGER_CMD];
  int ok;

  if (entry == NULL)
    return -1;
  touched = cJSON_GetObjectItemCaseSensitive (entry, "touched");
  hunks = cJSON_GetObjectItemCaseSensitive (entry, "hunks");
  first = cJSON_GetObjectItemCaseSensitive (entry, "first");
  ok = copy_json_string (touched, touched_text, sizeof (touched_text)) == 0 && cJSON_IsNumber (hunks);
  if (ok)
    {
      first_text[0] = 0;
      if (first != NULL && copy_json_string (first, first_text, sizeof (first_text)) != 0)
        ok = 0;
    }
  if (ok)
    {
      patch_forget (touched_text, (size_t)hunks->valuedouble, first_text[0] != 0 ? first_text : NULL);
      tool_undo_restore_pop (touched_text, (size_t)hunks->valuedouble, first_text[0] != 0 ? first_text : NULL);
    }
  cJSON_Delete (entry);
  return ok ? 0 : -1;
}

void
msg_note_read (const char *path, long offset, long limit, int is_dir)
{
  ledger_append (path, offset, limit, is_dir, NULL, 1);
}

void
msg_note_cmd_read (const char *path, const char *command)
{
  ledger_append (path, 1, 0, 0, command, 1);
}

int
msg_resume (const char *path)
{
  static char line[MESSAGE_SIZE + 8];
  static char quoted[MESSAGE_SIZE + 8];
  size_t restored = 0;
  size_t skipped = 0;
  FILE *file;

  file = fopen (path, "r");
  if (file == NULL)
    return -1;
  session_replay_begin ();
  while (fgets (line, sizeof (line), file) != NULL)
    {
      size_t length = strlen (line);
      cJSON *item;
      const char *role;
      MsgRole message_role;

      while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r'))
        line[--length] = 0;
      if (length == 0)
        continue;
      item = cJSON_Parse (line);
      role = cJSON_GetStringValue (cJSON_GetObjectItemCaseSensitive (item, "role"));
      if (role == NULL)
        skipped++;
      else if (strcmp (role, "_plan") == 0)
        {
          if (copy_json_string (cJSON_GetObjectItemCaseSensitive (item, "content"), current_plan,
                                sizeof (current_plan))
              == 0)
            plan_active = current_plan[0] != 0;
        }
      else if (strcmp (role, "_tasks") == 0)
        {
          char state[MAX_TASK_JSON];

          if (copy_json_string (cJSON_GetObjectItemCaseSensitive (item, "content"), state, sizeof (state)) < 0
              || tasks_restore (state) < 0)
            skipped++;
        }
      else if (strcmp (role, "_summary") == 0)
        {
          if (copy_json_string (cJSON_GetObjectItemCaseSensitive (item, "content"), context_summary,
                                sizeof (context_summary))
              == 0)
            summary_active = context_summary[0] != 0;
        }
      else if (strcmp (role, "_task") == 0)
        {
          /* A rewritten _task is what the pin held - the prompt itself, or
             its truncated form - so the stored text matches exactly and the
             prefix is its whole length. */
          if (copy_json_string (cJSON_GetObjectItemCaseSensitive (item, "content"), pinned_task,
                                sizeof (pinned_task))
              == 0)
            {
              task_pin_active = pinned_task[0] != 0;
              task_pin_prefix = strlen (pinned_task);
            }
        }
      else if (strcmp (role, "_read") == 0)
        {
          char record[2 * MAX_PATH + 128];

          if (copy_json_string (cJSON_GetObjectItemCaseSensitive (item, "content"), record,
                                sizeof (record))
              < 0
              || ledger_restore (record) < 0)
            skipped++;
        }
      else if (strcmp (role, "_patch") == 0)
        {
          char record[2 * MAX_PATH + 2 * MAX_LEDGER_CMD + 128];

          if (copy_json_string (cJSON_GetObjectItemCaseSensitive (item, "content"), record,
                                sizeof (record))
              < 0
              || patch_restore (record) < 0)
            skipped++;
        }
      else if (strcmp (role, "_undo") == 0)
        {
          /* The patch text is MAX_PATCH-bounded and escaped twice, so the
             record needs the scale msg_note_undo wrote it at; a record
             wider than this was never written — skip-not-truncate there
             becomes the refuse-here below. */
          static char record[2 * MAX_PATCH + 8 * PATH_MAX + MAX_LEDGER_CMD + 192];

          if (copy_json_string (cJSON_GetObjectItemCaseSensitive (item, "content"), record,
                                sizeof (record))
              < 0
              || undo_restore (record) < 0)
            skipped++;
        }
      else if (strcmp (role, "_undopop") == 0)
        {
          static char record[8 * PATH_MAX + MAX_LEDGER_CMD + 192];

          if (copy_json_string (cJSON_GetObjectItemCaseSensitive (item, "content"), record,
                                sizeof (record))
              < 0
              || undo_restore_pop (record) < 0)
            skipped++;
        }
      else
        {
          size_t quoted_length;

          if (strcmp (role, "user") == 0)
            message_role = ROLE_USER;
          else if (strcmp (role, "assistant") == 0)
            message_role = strstr (line, "\"tool_calls\"") != NULL ? ROLE_ASSISTANT_TOOLS : ROLE_ASSISTANT;
          else if (strcmp (role, "tool") == 0)
            message_role = ROLE_TOOL;
          else
            message_role = ROLE_SYSTEM;
          /* A transcript with no _task line predates pin logging, so its
             pin was the session's first prompt: restore that here, before
             the window's later folds can drop it. */
          if (message_role == ROLE_USER && !task_pin_active)
            {
              const char *content =
                  cJSON_GetStringValue (cJSON_GetObjectItemCaseSensitive (item, "content"));

              if (content != NULL)
                (void) msg_pin_task (content);
            }
          if (message_role == ROLE_SYSTEM)
            skipped++;
          else if (quote_undecodable_bytes (line, length, quoted, sizeof (quoted), &quoted_length) < 0
                   || msg_add (quoted, quoted_length, message_role) < 0)
            skipped++;
          else
            restored++;
        }
      cJSON_Delete (item);
    }
  session_replay_end ();
  fclose (file);
  print_formatted ("[session] resumed %zu messages from %s\n", restored, path);
  if (tasks_active ())
    {
      const char *body = tasks_render_body ();

      print_formatted ("[session] restored task state: %d task(s)\n", tasks_count ());
      if (body != NULL)
        print_data_line (body, strlen (body));
    }
  if (ledger_count != 0)
    print_formatted ("[session] restored the read ledger: %zu entr%s\n", ledger_count,
                     ledger_count == 1 ? "y" : "ies");
  if (patch_count != 0)
    print_formatted ("[session] restored the patch worklog: %zu entr%s\n", patch_count,
                     patch_count == 1 ? "y" : "ies");
  if (tool_undo_count () != 0)
    print_formatted ("[session] restored the undo journal: %zu entr%s\n", tool_undo_count (),
                     tool_undo_count () == 1 ? "y" : "ies");
  return 0;
}

void
msg_record_usage (const cJSON *response)
{
  const cJSON *stats = cJSON_GetObjectItemCaseSensitive (response, "usage");
  const cJSON *item;

  response_rounds++;
  if (!cJSON_IsObject (stats))
    return;
  item = cJSON_GetObjectItemCaseSensitive (stats, "prompt_tokens");
  if (cJSON_IsNumber (item))
    {
      last_prompt_tokens = (long)item->valuedouble;
      total_prompt_tokens += last_prompt_tokens;
    }
  item = cJSON_GetObjectItemCaseSensitive (stats, "completion_tokens");
  if (cJSON_IsNumber (item))
    total_completion_tokens += (long)item->valuedouble;
}

static void
format_token_count (char *buffer, size_t capacity, long tokens)
{
  if (tokens < 1000)
    snprintf (buffer, capacity, "%ld", tokens);
  else
    snprintf (buffer, capacity, "%.1fk", (double)tokens / 1000.0);
}

void
msg_print_usage_summary (void)
{
  char in_text[24];
  char out_text[24];
  char context_text[24];
  char compact_text[32];

  if (response_rounds == 0)
    return;
  format_token_count (in_text, sizeof (in_text), total_prompt_tokens);
  format_token_count (out_text, sizeof (out_text), total_completion_tokens);
  format_token_count (context_text, sizeof (context_text), last_prompt_tokens);
  if (compaction_count > 0)
    snprintf (compact_text, sizeof (compact_text), ", compacted ×%d", compaction_count);
  else
    compact_text[0] = 0;
  /* Keep the summary off a partial line, such as the prompt label left
     behind by Ctrl+C at an idle prompt. */
  print_line_break ();
  print_formatted ("[usage] tokens: %s in / %s out, %ld rounds, context %s%s\n", in_text, out_text, response_rounds,
                   context_text, compact_text);
}

/* Case-insensitive substring test over the first limit bytes: a match
   must start inside the span, but may run past its end. ASCII letters
   fold; every other byte compares exactly, which is all the non-ASCII
   marker below needs. */
static int
contains_case_insensitive (const char *text, size_t limit, const char *needle)
{
  size_t needle_length = strlen (needle);
  size_t start;

  for (start = 0; start < limit && text[start] != 0; start++)
    {
      size_t offset;

      for (offset = 0; offset < needle_length; offset++)
        {
          char left = text[start + offset];

          if (left == 0)
            return 0;
          if (tolower ((unsigned char) left) != tolower ((unsigned char) needle[offset]))
            break;
        }
      if (offset == needle_length)
        return 1;
    }
  return 0;
}

/* A fold reply that is not a summary poisons every later request: the
   pinned block is introduced as "treat it as reliable", so a reply that
   continues the folded transcript ("Let me fix the checklist, then ...")
   or re-emits a tool call (<function_calls>[...]) rides every round until
   the session ends, and the run drifts on a "summary" that is really a
   mid-task utterance - the disorientation behind degenerate one-word
   answers at the idle prompt. Plain-text fragments and the prompt's
   report-never-continue clause are the first defense; this shape check is
   the second. Precision beats recall: a wrongly rejected reply only costs
   the fold (the caller falls back to plain pruning), so the markers stay
   limited to shapes no legitimate summary takes. */
static int
fold_reply_is_degenerate (const char *text)
{
  /* Intent phrases match only in the opening span: a continuation
     announces itself up front ("Let me fix the checklist, then ..."),
     while a legitimate summary can quote the agent's plans or past words
     ("open threads: I'll resume at line 400") anywhere - usually near
     its end. "let me" (English and Mandarin) covers the observed
     continuation openers; "i'll" / "i'm going to" the short forms.
     "i will" is deliberately absent - it opens real summaries ("I will
     assume the task is X unless corrected") often enough to cost more
     folds than it saves. */
  static const size_t intent_span = 240;
  static const char *const intents[] = {
    "let me", "i'll", "i'm going to", "i am going to", "\xe8\xae\xa9\xe6\x88\x91",
  };
  size_t skipped = strspn (text, " \t\r\n");
  size_t index;

  if (text[skipped] == '{' || text[skipped] == '[')
    return 1;
  if (strstr (text, "<function_calls>") != NULL)
    return 1;
  for (index = 0; index < sizeof (intents) / sizeof (intents[0]); index++)
    if (contains_case_insensitive (text, skipped + intent_span, intents[index]))
      return 1;
  return 0;
}

/* One folded message rendered as a plain-text transcript line. The fold
   request used to embed the messages as raw JSON; a chat model reading
   tool-call JSON as a live conversation would continue it - or re-emit a
   tool call outright, <function_calls> and all - instead of folding it,
   and that reply became the pinned summary. Plain text with tool calls
   reduced to name and argument digest keeps what the summary needs (who
   said what, which call with which arguments, what came back) while
   removing the shape that says "continue me". */
static int
append_fragment_line (Buffer *buffer, const Message *message)
{
  static const size_t digest_bytes = 192;
  static const char truncated_mark[] = "... [truncated]";
  cJSON *parsed;
  const cJSON *content;
  const cJSON *calls;
  const char *role_label = "system";

  if (message->role == ROLE_USER)
    role_label = "user";
  else if (message->role == ROLE_ASSISTANT || message->role == ROLE_ASSISTANT_TOOLS)
    role_label = "assistant";
  else if (message->role == ROLE_TOOL)
    role_label = "tool result";
  /* Every fragment byte rides inside a JSON string body, so even the
     literal separators go through the escaping append: a raw newline
     there would break the whole fold request. */
  if (append_json_string_body (buffer, role_label, strlen (role_label)) < 0
      || append_json_string_body (buffer, ": ", 2) < 0)
    return -1;
  /* Parse with the stored length: the json buffer is not contractually
     NUL-terminated, and a fragment that fails to parse simply fails the
     fold (the caller prunes plainly) rather than crashing it. */
  parsed = cJSON_ParseWithLength (message->json, message->length);
  if (parsed == NULL)
    return -1;
  content = cJSON_GetObjectItemCaseSensitive (parsed, "content");
  if (cJSON_IsString (content))
    {
      if (append_json_string_body (buffer, content->valuestring, strlen (content->valuestring)) < 0
          || append_json_string_body (buffer, "\n", 1) < 0)
        goto fail;
    }
  else if (append_json_string_body (buffer, "(no text)\n", strlen ("(no text)\n")) < 0)
    goto fail;
  calls = cJSON_GetObjectItemCaseSensitive (parsed, "tool_calls");
  if (cJSON_IsArray (calls))
    {
      const cJSON *entry;

      cJSON_ArrayForEach (entry, calls)
      {
        const cJSON *function = cJSON_GetObjectItemCaseSensitive (entry, "function");
        const cJSON *name = cJSON_GetObjectItemCaseSensitive (function, "name");
        const cJSON *arguments = cJSON_GetObjectItemCaseSensitive (function, "arguments");
        size_t length = cJSON_IsString (arguments) ? strlen (arguments->valuestring) : 0;
        size_t shown = length > digest_bytes ? digest_bytes : length;

        if (append_json_string_body (buffer, "  tool call: ", strlen ("  tool call: ")) < 0)
          goto fail;
        if (cJSON_IsString (name)
            && append_json_string_body (buffer, name->valuestring, strlen (name->valuestring)) < 0)
          goto fail;
        if (append_json_string_body (buffer, " with ", strlen (" with ")) < 0)
          goto fail;
        if (shown != 0 && append_json_string_body (buffer, arguments->valuestring, shown) < 0)
          goto fail;
        if (shown < length
            && append_json_string_body (buffer, truncated_mark, sizeof (truncated_mark) - 1) < 0)
          goto fail;
        if (append_json_string_body (buffer, "\n", 1) < 0)
          goto fail;
      }
    }
  cJSON_Delete (parsed);
  return 0;
fail:
  cJSON_Delete (parsed);
  return -1;
}

/* Context compaction: fold messages[start..end) into the pinned summary
   with one buffered summarize request, so pruning keeps the task thread
   instead of deleting it. Any failure returns -1 and the caller falls back
   to plain pruning; success returns the number of messages removed. */
int
msg_compact (size_t start, size_t end)
{
  static char body[MAX_SUMMARY_REQUEST];
  static char reply[MAX_RESPONSE];
  static const char fragment_prefix[] =
      "\n\nConversation fragments to fold (plain-text transcript of past turns):\n";
  const char *response = NULL;
  cJSON *parsed;
  const cJSON *choices;
  const cJSON *message;
  const cJSON *content;
  Buffer buffer = { body, sizeof (body), 0 };
  size_t index;
  size_t summary_length;

  if (end <= start || end > message_count)
    return -1;
  if (buffer_append_string (&buffer, "{\"model\":") < 0 || append_json_text (&buffer, msg_model) < 0
      || buffer_append_string (&buffer, ",\"messages\":[{\"role\":\"system\",\"content\":") < 0
      || append_json_text (&buffer, summarize_prompt) < 0
      || buffer_append_string (&buffer, "},{\"role\":\"user\",\"content\":\"") < 0
      || append_json_string_body (&buffer, "Existing summary:\n", strlen ("Existing summary:\n")) < 0)
    return -1;
  if (summary_active)
    {
      if (append_json_string_body (&buffer, context_summary, strlen (context_summary)) < 0)
        return -1;
    }
  else if (append_json_string_body (&buffer, "(none)", strlen ("(none)")) < 0)
    return -1;
  /* The worklog rides into the fold request too, so the summary the model
     keeps names the edits it already made instead of trusting summary
     discipline to remember them. */
  if (patch_count != 0)
    {
      static const char worklog_prefix[] =
          "\n\nPatches already applied this session (your own edits):\n";
      char text[MAX_PATH + MAX_LEDGER_CMD + 96];
      size_t patch_index;

      if (append_json_string_body (&buffer, worklog_prefix, sizeof (worklog_prefix) - 1) < 0)
        return -1;
      for (patch_index = 0; patch_index < patch_count; patch_index++)
        {
          format_patch_entry (&patch_ledger[patch_index], text, sizeof (text));
          if (append_json_string_body (&buffer, text, strlen (text)) < 0
              || append_json_string_body (&buffer, "\n", 1) < 0)
            return -1;
        }
    }
  if (append_json_string_body (&buffer, fragment_prefix, sizeof (fragment_prefix) - 1) < 0)
    return -1;
  for (index = start; index < end; index++)
    {
      if (append_fragment_line (&buffer, &messages[index]) < 0)
        return -1;
    }
  if (buffer_append_string (&buffer, "\"}]}") < 0)
    return -1;
  /* The fold's summarize round trip can sit silent for a whole API
     timeout, and the [context] lines below only print once it returns:
     without this line the pause reads as a stuck idle prompt. */
  print_line_break ();
  print_formatted ("[context] Folding %zu message(s) into the running summary...\n", end - start);
  /* The request itself rides the threaded wait loop, so the wait is
     visible (heartbeat, request markers the TUI turns into its working
     border) and ESC or Ctrl+C can unwind it. Buffered, single-shot,
     nothing streamed: this is internal bookkeeping, and a failure simply
     falls back to plain pruning. Single attempt, so its reason line is a
     final one. The fold runs between the turn's rounds k and k+1, so the
     round state stays as the turn left it: the wait's indicators keep
     the round/wrap-up segments (under their rounds-consumed reading)
     instead of going blank mid-turn, and the turn loop republishes the
     next round before its request. */
  {
    int fold_result = transport_post_endpoint_threaded (body, buffer.length, &response, reply);

    /* An ESC read inside the fold's live-input window is spent there: the
       gesture keeps the session alive, so the flags clear here rather
       than leaking to the idle prompt, whose interrupted check would
       read them as a fresh Ctrl+C and end the run. A SIGINT keeps its
       flags — the run should still end. */
    if (esc_interrupted)
      {
        esc_interrupted = 0;
        interrupted = 0;
      }
    if (fold_result < 0)
      return -1;
  }
  parsed = cJSON_Parse (response);
  if (parsed == NULL)
    return -1;
  msg_record_usage (parsed);
  choices = cJSON_GetObjectItemCaseSensitive (parsed, "choices");
  message = cJSON_GetObjectItemCaseSensitive (cJSON_GetArrayItem (choices, 0), "message");
  content = cJSON_GetObjectItemCaseSensitive (message, "content");
  if (!cJSON_IsString (content) || content->valuestring[0] == 0)
    {
      cJSON_Delete (parsed);
      return -1;
    }
  if (fold_reply_is_degenerate (content->valuestring))
    {
      cJSON_Delete (parsed);
      print_line_break ();
      print_formatted ("[context] Fold reply is not a summary; pruning plainly instead.\n");
      return -1;
    }
  summary_length = strlen (content->valuestring);
  if (summary_length >= sizeof (context_summary) - strlen ("\n[summary truncated]"))
    {
      summary_length = sizeof (context_summary) - strlen ("\n[summary truncated]") - 1;
      memcpy (context_summary, content->valuestring, summary_length);
      memcpy (context_summary + summary_length, "\n[summary truncated]", strlen ("\n[summary truncated]") + 1);
    }
  else
    memcpy (context_summary, content->valuestring, summary_length + 1);
  cJSON_Delete (parsed);
  summary_active = 1;
  compaction_count++;
  memmove (messages + start, messages + end, (message_count - end) * sizeof (messages[0]));
  message_count -= end - start;
  /* The fold is the moment a model loses its bearings, so one user-role
     line lands in the window right where the folded turns were, pointing
     it back at the ledger and the pinned state instead of the files it
     just lost. A failure is ignored: the ledger itself still rides every
     request, and compaction must never cost the session. */
  if (ledger_count != 0)
    (void) msg_add_text ("user", compaction_directive, 0);
  session_rewrite_compacted ();
  /* Same mid-line hazard as the plain drop: compaction can fire right
     after streamed output or a raw log tail. */
  print_line_break ();
  print_formatted ("[context] Compacted %zu message(s) into the running summary.\n", end - start);
  if (ledger_count != 0)
    print_formatted ("[context] The read ledger (%zu entr%s) stays pinned across the fold.\n", ledger_count,
                     ledger_count == 1 ? "y" : "ies");
  return (int) (end - start);
}

size_t
msg_count (void)
{
  return message_count;
}

const Message *
msg_at (size_t index)
{
  return &messages[index];
}

void
msg_shed_last_user (void)
{
  if (msg_count () > 0 && msg_at (msg_count () - 1)->role == ROLE_USER)
    message_count--;
}

void
msg_clear (void)
{
  message_count = 0;
  plan_active = 0;
  current_plan[0] = 0;
  tasks_clear ();
  summary_active = 0;
  context_summary[0] = 0;
  task_pin_active = 0;
  pinned_task[0] = 0;
  task_pin_prefix = 0;
  window_loss_round = -1;
  treadmill_pending = 0;
  treadmill_sent = 0;
  ledger_count = 0;
  ledger_bytes = 0;
  patch_count = 0;
  patch_bytes = 0;
}

/* The STANDING REQUEST pin as an emittable block of its own: the request
   builder rides it ahead of the window's conversation, never behind it.
   A pin that trailed the user's newest message read as the live ask -
   models answered the restated standing request and ignored the prompt
   the user had just typed - so placement is half the feature. Returns 1
   when the block was emitted, 0 when no pin is active or the window
   still holds the prompt itself, and -1 on a buffer error. */
int
msg_append_task_pin (Buffer *buffer)
{
  size_t index;
  int in_window = 0;

  if (!task_pin_active)
    return 0;
  /* The pin rides only once the window no longer holds the prompt itself
     - restating a message the model can still read is pure redundancy,
     and the fold runs between requests, so the first request without the
     window copy is also the first with the pin: no gap. The prompt is not
     necessarily the window's first user message: shell-command context
     lines precede it, so every user message gets the check. */
  for (index = 0; index < message_count && !in_window; index++)
    if (messages[index].role == ROLE_USER)
      {
        cJSON *parsed = cJSON_ParseWithLength (messages[index].json, messages[index].length);
        const cJSON *content = cJSON_GetObjectItemCaseSensitive (parsed, "content");

        /* The window copy and the pin come from the same prompt, so a
           prefix match means the standing request is still there - even
           when the pin capped a prompt too big to store whole. */
        if (cJSON_IsString (content))
          in_window = strncmp (content->valuestring, pinned_task, task_pin_prefix) == 0;
        cJSON_Delete (parsed);
      }
  if (in_window)
    return 0;
  {
    char task_json[2 * MAX_SUMMARY + 256];
    Buffer task_buffer = { task_json, sizeof (task_json), 0 };

    if (buffer_append_string (&task_buffer, "{\"role\":\"system\",\"content\":\"") < 0
        || append_json_string_body (&task_buffer, task_header, sizeof (task_header) - 1) < 0
        || append_json_string_body (&task_buffer, pinned_task, strlen (pinned_task)) < 0
        || buffer_append_string (&task_buffer, "\"}") < 0)
      return -1;
    if (buffer_append (buffer, task_json, task_buffer.length) < 0)
      return -1;
  }
  return 1;
}

int
msg_append_context (Buffer *buffer)
{
  /* Whether anything rides in the messages array yet - the window's own
     messages or an earlier pinned block - so each block separates
     itself with a comma even when the window is empty and several
     blocks are active at once. */
  int appended = msg_count () != 0;

  /* The compacted summary rides ahead of the plan so the folded turns
     outlive pruning, exactly like the plan itself. */
  if (summary_active)
    {
      char summary_json[2 * MAX_SUMMARY + 256];
      Buffer summary_buffer = { summary_json, sizeof (summary_json), 0 };

      if (buffer_append_string (&summary_buffer, "{\"role\":\"system\",\"content\":\"") < 0
          || append_json_string_body (&summary_buffer, summary_header, sizeof (summary_header) - 1) < 0
          || append_json_string_body (&summary_buffer, context_summary, strlen (context_summary)) < 0
          || buffer_append_string (&summary_buffer, "\"}") < 0)
        return -1;
      if (appended && buffer_append_string (buffer, ",") < 0)
        return -1;
      if (buffer_append (buffer, summary_json, summary_buffer.length) < 0)
        return -1;
      appended = 1;
    }
  /* The read ledger rides between the summary and the plan: what the file
     tools already returned this session, as a mechanical fact the model
     cannot forget and does not have to maintain. */
  if (ledger_count != 0)
    {
      char ledger_json[2 * (MAX_LEDGER_BYTES + 256) + 256];
      Buffer ledger_buffer = { ledger_json, sizeof (ledger_json), 0 };
      size_t read_index;

      if (buffer_append_string (&ledger_buffer, "{\"role\":\"system\",\"content\":\"") < 0
          || append_json_string_body (&ledger_buffer, ledger_header, sizeof (ledger_header) - 1) < 0)
        return -1;
      for (read_index = 0; read_index < ledger_count; read_index++)
        {
          char text[MAX_PATH + 64];

          if (read_index != 0 && buffer_append_string (&ledger_buffer, ", ") < 0)
            return -1;
          format_ledger_entry (&read_ledger[read_index], text, sizeof (text));
          if (append_json_string_body (&ledger_buffer, text, strlen (text)) < 0)
            return -1;
        }
      if (append_json_string_body (&ledger_buffer, ledger_tail, sizeof (ledger_tail) - 1) < 0
          || buffer_append_string (&ledger_buffer, "\"}") < 0)
        return -1;
      if (appended && buffer_append_string (buffer, ",") < 0)
        return -1;
      if (buffer_append (buffer, ledger_json, ledger_buffer.length) < 0)
        return -1;
      appended = 1;
    }
  /* The treadmill notice rides exactly one request, pinned behind the
     summary and ledger it points at. The supervisor line rides the same
     request thread's drain, so the run log names the trajectory while
     the round is still in flight. */
  if (treadmill_pending)
    {
      if (appended && buffer_append_string (buffer, ",") < 0)
        return -1;
      if (buffer_append_string (buffer, "{\"role\":\"user\",\"content\":\"") < 0
          || append_json_string_body (buffer, treadmill_notice, sizeof (treadmill_notice) - 1) < 0
          || buffer_append_string (buffer, "\"}") < 0)
        return -1;
      /* Only a complete append spends the latch: a failed build retries
         on the next request instead of losing the notice. */
      treadmill_pending = 0;
      treadmill_sent = 1;
      print_formatted ("[treadmill notice sent]\n");
    }
  /* The patch worklog rides right behind the read ledger: the model's own
     edits, pinned outside messages[] so a fold cannot lose them. A
     post-fold round then knows what it changed without re-reading the
     files it itself just wrote. */
  if (patch_count != 0)
    {
      char patch_json[2 * MAX_LEDGER_BYTES + 512];
      Buffer patch_buffer = { patch_json, sizeof (patch_json), 0 };
      char text[MAX_PATH + MAX_LEDGER_CMD + 96];
      size_t patch_index;

      if (buffer_append_string (&patch_buffer, "{\"role\":\"system\",\"content\":\"") < 0
          || append_json_string_body (&patch_buffer, patch_header, sizeof (patch_header) - 1) < 0)
        return -1;
      for (patch_index = 0; patch_index < patch_count; patch_index++)
        {
          if (patch_index != 0 && append_json_string_body (&patch_buffer, ", ", 2) < 0)
            return -1;
          format_patch_entry (&patch_ledger[patch_index], text, sizeof (text));
          if (append_json_string_body (&patch_buffer, text, strlen (text)) < 0)
            return -1;
        }
      if (append_json_string_body (&patch_buffer, patch_tail, sizeof (patch_tail) - 1) < 0
          || buffer_append_string (&patch_buffer, "\"}") < 0)
        return -1;
      if (appended && buffer_append_string (buffer, ",") < 0)
        return -1;
      if (buffer_append (buffer, patch_json, patch_buffer.length) < 0)
        return -1;
      appended = 1;
    }
  /* The plan rides as a fresh trailing system message so it never goes
     stale and survives context pruning of older turns. */
  if (plan_active)
    {
      char plan_json[2 * MAX_PLAN + 256];
      Buffer plan_buffer = { plan_json, sizeof (plan_json), 0 };

      if (buffer_append_string (&plan_buffer, "{\"role\":\"system\",\"content\":\"") < 0
          || append_json_string_body (&plan_buffer, plan_header, sizeof (plan_header) - 1) < 0
          || append_json_string_body (&plan_buffer, current_plan, strlen (current_plan)) < 0
          || buffer_append_string (&plan_buffer, "\"}") < 0)
        return -1;
      if (appended && buffer_append_string (buffer, ",") < 0)
        return -1;
      if (buffer_append (buffer, plan_json, plan_buffer.length) < 0)
        return -1;
      appended = 1;
    }
  /* The structured task state rides last, as the most current truth:
     every request carries it whole, so rounds and pruning cannot lose
     the thread of a long task. */
  if (tasks_active ())
    {
      /* Static, not on the stack: 2 * MAX_TASK_RENDER + 256 bytes
         overflows the 128 KiB stack musl hands the worker thread that
         builds the request body (transport.c); glibc gives that thread
         8 MiB, which is why the gcc build hides it. One request is in
         flight at a time - the wait loop joins before the next - and
         each build resets task_buffer.length, so reuse is safe; the
         same shape as the static json in tasks_state_json. */
      static char task_json[2 * MAX_TASK_RENDER + 256];
      Buffer task_buffer = { task_json, sizeof (task_json), 0 };
      const char *render = tasks_render ();

      if (render != NULL)
        {
          if (buffer_append_string (&task_buffer, "{\"role\":\"system\",\"content\":\"") < 0
              || append_json_string_body (&task_buffer, render, strlen (render)) < 0
              || buffer_append_string (&task_buffer, "\"}") < 0)
            return -1;
          if (appended && buffer_append_string (buffer, ",") < 0)
            return -1;
          if (buffer_append (buffer, task_json, task_buffer.length) < 0)
            return -1;
        }
    }
  return 0;
}

void
msg_note_compaction (void)
{
  compaction_round = response_rounds;
}

int
msg_compaction_count (void)
{
  return compaction_count;
}

int
msg_summary_active (void)
{
  return summary_active;
}
