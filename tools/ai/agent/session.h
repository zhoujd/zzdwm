#ifndef AI_SESSION_H
#define AI_SESSION_H

#include <stddef.h>

/* Transcript persistence: this module owns the .ai/<name>.jsonl format
   and is the only code that writes or reads session files. The file is
   opened lazily on the first logged line and flushed per line, so a kill
   loses at most the in-flight line. Without -S, --continue, or --resume
   there is no target: nothing is written and .ai/ is never created.
   Callers set the target once at startup (session_set_name,
   session_target_set, find_newest_session) and then only log records. */

/* -S <name>: record the name and target .ai/<name>.jsonl for appending.
   The name must already be validated (non-empty plain filename part
   shorter than MAX_NAME, as valid_session_name checks). */
void session_set_name (const char *name);

/* Whether -S named a session. A named --continue that finds nothing
   still starts recording at the named target; an unnamed one stays
   ephemeral. */
int session_named (void);

/* The -S name, "" when the run is unnamed. The pointer stays valid for
   the run; the name only changes through session_set_name. */
const char *session_name (void);

/* --resume <path>: append to that explicit file instead of a .ai/ path.
   The path must be shorter than MAX_PATH (the target buffer's size) and
   is responsible for its own parent directory. */
void session_target_set (const char *path);

/* Drop the target so the run stays ephemeral. */
void session_target_clear (void);

/* The current transcript target; "" means no transcript is kept. The
   pointer stays valid for the run; the target only changes through the
   functions above. */
const char *session_target (void);

/* --continue without -S: pick the newest .jsonl under .ai/ — named
   sessions and the legacy session.jsonl compete on mtime, one second of
   resolution and first match winning ties. Leaves the target empty when
   nothing is saved. */
void find_newest_session (void);

/* --list: print one line per saved transcript under .ai/, newest first,
   with mtime, size, and a buffered line count. A missing or empty .ai/
   prints a no-sessions note. Returns 0: listing is never an error. */
int session_list (void);

/* --prune <days>: unlink every transcript under .ai/ whose mtime is
   older than <days> days, printing each removal, after a y/n answer read
   from stdin when it is a tty and from /dev/tty otherwise, so piped
   input cannot confirm a deletion. Returns 0 when the files are gone,
   there was nothing to prune, or the answer declined; -1 when the
   answer cannot be read or an unlink fails. */
int session_prune (long days);

/* Mark this run as a delegated subagent: its transcript is the task tool
   result in the parent's session, so a second writer appending to the
   same file would be corruption for no benefit and all saving is
   suppressed. Call once after the environment is loaded; the flag never
   changes afterwards. */
void session_subagent_set (int active);

/* Whether a replay is currently restoring messages into the store: the
   message-append path skips transcript writes and the drop-oldest window
   while it runs, so the file is not duplicated into itself. */
int session_replaying (void);

/* Bracket the replay loop that restores a saved session. */
void session_replay_begin (void);
void session_replay_end (void);

/* Append the CURRENT TASK PLAN record: {"role":"_plan","content":...}.
   Skipped while replaying or after a save failure. */
void session_log_plan (const char *checklist);

/* Append the structured task-state record: {"role":"_tasks","content":...}
   where content is the canonical state JSON. The latest record wins on
   replay. Skipped while replaying or after a save failure. */
void session_log_tasks (const char *state_json);

/* Append one read-ledger record: {"role":"_read","content":...} where
   content is the entry's fields (path, offset, limit, dir, and cmd for
   a read-shaped terminal command) as a JSON object text. Replayed in
   order, so a ledger beyond the cap evicts its oldest on restore just
   as it did live. Skipped while replaying or after a save failure. */
void session_log_read (const char *path, long offset, long limit, int is_dir, const char *command);

/* Append the CONVERSATION SUMMARY record the compacted transcript
   restarts with: {"role":"_summary","content":...}. Returns 0, or -1
   when the record cannot be represented in the bounded line; the caller
   then abandons the rewrite. */
int session_log_summary (const char *text);

/* Append one record line verbatim (a stored message object) and flush it
   to disk. The one primitive every transcript writer funnels through. */
void session_write_line (const char *line, size_t length);

/* /new: truncate the transcript and start recording fresh, so --continue
   then replays what was on screen, not replaced context. */
void session_restart (void);

/* Compaction rewrote history, so the transcript is rebuilt from the live
   conversation: this truncates and reopens the file. Returns 1 when the
   rewrite may proceed, 0 when saving is off, failed, or suppressed (the
   subagent rule) or the file cannot be opened — after which no record
   must be written, because the write path would fall back to appending
   to the old file. */
int session_rewrite_begin (void);

#endif
