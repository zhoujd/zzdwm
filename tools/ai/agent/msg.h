/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_MSG_H
#define AI_MSG_H

#include <stddef.h>

#include "def.h"
#include "util.h"
#include "cJSON.h"

/* Roles decide what the drop window may remove: system messages stay,
   the last user message stays (the endpoint rejects a conversation
   without any user turn), an assistant tool call is dropped together
   with its tool replies so no reply is left orphaned. */
typedef enum
{
  ROLE_SYSTEM,
  ROLE_USER,
  ROLE_ASSISTANT,
  ROLE_ASSISTANT_TOOLS,
  ROLE_TOOL
} MsgRole;

/* One stored conversation message: the exact JSON object the endpoint
   receives, its byte length, and the role that decides what pruning and
   compaction may drop. */
typedef struct
{
  char json[MESSAGE_SIZE];
  size_t length;
  MsgRole role;
} Message;

/* Append one stored message (the exact JSON object and its role). The
   window applies its drop-oldest rule when full, and the compaction
   trigger folds the oldest turn into the pinned summary first; a
   message that still cannot fit returns -1. Non-system messages are
   written to the session transcript unless a replay is running. */
int msg_add (const char *json, size_t length, MsgRole role);

/* Append a message built from role and plain-text content (the JSON
   object is formed here with the shared encoder). system selects the
   system role; 0 gives the user role. Returns msg_add's result. */
int msg_add_text (const char *role, const char *content, int system);

/* Pin the session's standing request for the request builder's pinned
   blocks, so context compaction cannot fold the task statement away.
   The newest prompt replaces the pin; steering never re-pins. A
   replacement logs a _task transcript line, replay excepted. */
int msg_pin_task (const char *text);

/* Window size and read access (entries stay owned by the module). */
size_t msg_count (void);
const Message *msg_at (size_t index);

/* Drop the oldest prunable unit (system stays, the last user stays, an
   assistant tool call drags its tool replies); a status line is printed
   when something is dropped. */
void msg_drop_oldest (void);

/* Forget the unsent last message after a failed request: a failed
   endpoint call leaves the prompt stored, and when nothing older can be
   pruned the prompt is removed so the conversation stays sendable for
   the next turn. No-op when the last message is not a user message. */
void msg_shed_last_user (void);

/* Record usage numbers from an endpoint response and print the final
   [usage] summary line. */
void msg_record_usage (const cJSON *response);
void msg_print_usage_summary (void);

/* Fold messages[start..end) into the pinned summary with one buffered
   summarize request; a failure returns -1 and the caller falls back to
   plain pruning, success returns the number of messages removed. */
int msg_compact (size_t start, size_t end);

/* Rate-limit bookkeeping after a successful compaction: the next
   automatic compaction attempt waits for the usual quiet rounds. */
void msg_note_compaction (void);

/* The fold count this session ran, the number the [usage] summary
   prints as "compacted ×N"; the empty-final-response exit names it so
   the supervisor tail reads degraded at a glance. */
int msg_compaction_count (void);

/* Whether a compacted summary is pinned (folded live or restored from a
   session): context pressure has been reached, so terse final replies
   read as disorientation rather than brevity. */
int msg_summary_active (void);

/* Record one successful read_file or list_dir in the read ledger: the
   path as the model addressed it, the requested range for a file read,
   and whether the entry is a directory listing. The dispatcher calls
   this per served file-tool access, the entry rides the session
   transcript as a _read line, and the rendered block is pinned into
   every later request — a mechanical record compaction cannot drop. */
void msg_note_read (const char *path, long offset, long limit, int is_dir);
/* One read-shaped terminal command (sed/grep/cat/head/tail) named
   `path`; `command` is the command segment that named it, truncated to
   fit the entry. Same ledger, same pinning, never the output. */
void msg_note_cmd_read (const char *path, const char *command);
/* One successfully applied search_replace call: the touched path (a ", "-
   joined list for multi-file patches), the hunk count, and the first
   hunk's opening change line for quick recognition. Same ledger, caps,
   and request pinning as reads — the diff itself is never stored. */
void msg_note_patch (const char *path, size_t hunks, const char *first);
/* Record one applied patch for the undo journal's session record: the
   patch text verbatim plus the touched path list, hunk count, and first
   change line, so --continue rebuilds the undo stack exactly as it was
   live. */
void msg_note_undo (const char *patch, const char *touched, size_t hunks, const char *first);
/* Withdraw the newest journal record that /undo just reverted: the
   transcript's _undopop line, mirroring msg_note_undo above. */
void msg_note_undo_pop (const char *touched, size_t hunks, const char *first);

/* Append the STANDING REQUEST pin as a standalone system block into
   `buffer`, for the request builder to ride ahead of the window's
   conversation messages - never behind the user's newest prompt, where
   a restated standing request upstages the live ask. Returns 1 when the
   block was emitted, 0 when no pin is active or the window still holds
   the prompt itself, and -1 on a buffer error. */
int msg_append_task_pin (Buffer *buffer);

/* Append the pinned summary, read ledger, legacy plan, and structured
   task state as trailing system messages to a request's message array
   being built into `buffer` (blocks separate themselves with commas as
   needed). Returns -1 on a buffer error. */
int msg_append_context (Buffer *buffer);

/* Clear the window and the plan/summary/task state (a fresh
   conversation); transcript rewrite of a compacted conversation is
   handled inside. */
void msg_clear (void);

/* Replay a saved session transcript into the window (skips system
   lines, quotes undecodable bytes, applies the drop window as usual).
   Returns 0 on success, -1 when the file cannot be read. */
int msg_resume (const char *path);

/* The model name for the internal summarize request; ai.c keeps this
   in sync whenever the configured or switched model changes. */
void msg_set_model (const char *name);

/* The current model name, for one-shot requests built outside the main
   request path. */
const char *msg_model_name (void);

#endif
