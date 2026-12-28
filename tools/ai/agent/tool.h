/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_TOOL_H
#define AI_TOOL_H

#include <limits.h>
#include <stddef.h>

#include "def.h"

/* The Makefile hands every header to the compiler on its own, where musl
   hides PATH_MAX from a bare -std=c11 unit; glibc always defines it. */
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* A patch must also survive stream delivery: tool-call arguments arrive
   as a JSON-escaped string, and a newline-heavy patch roughly doubles, so
   MAX_STREAM_ARGUMENTS below is sized for 2 * MAX_PATCH. A full patch
   therefore always arrives unless its escape density is pathological
   (every byte escaped six ways), which lands in the recoverable per-call
   overflow error instead of a megabyte-scale static buffer. 36 KiB also
   clears every patch observed in practice with room to spare. */
#define MAX_PATCH (36 * 1024)
/* Delivery bound for one call's assembled arguments: a worst-case-escaped
   MAX_PATCH patch plus a full command's worth of JSON wrapper slack. The
   tool layer reports this number in its overflow error, so both layers
   must share it. */
#define MAX_STREAM_ARGUMENTS (2 * MAX_PATCH + MAX_COMMAND + 1024)
#define MAX_PATCHABLE_FILE (1024 * 1024)
#define TOOL_OUTPUT_SIZE (64 * 1024)
/* The line length both readers stop at: read_file splits longer lines
   and numbers them as two, and grep skips longer lines unmatched (a
   truncated line could report a false hit or miss a real one past the
   cut). */
#define MAX_TOOL_LINE 65536
/* read_file's array form: the bound on the paths array. Two through
   MAX_READ_PATHS whole-file reads ride one reply inside the shared
   TOOL_OUTPUT_SIZE budget, keeping one call's sections, ledger notes,
   and re-encoded arguments bounded. */
#define MAX_READ_PATHS 8
/* Typed ops journaled per patch, one per hunk: the bound that keeps a
   journal entry fixed-size. A patch with more hunks is still applied
   and journaled, but marked not invertible. */
#define MAX_UNDO_OPS 64

/* Line ranges recorded per hunk while a patch applies, the bound on the
   range table behind the per-hunk detail in the patch status line. A
   patch with more hunks still applies; the status just drops the
   detail. */
#define MAX_HUNK_RANGES 96

/* One tool call as the model issued it: identity, the parsed fields the
   dispatcher fills in (command, task_state arguments, the ask_user
   question, path, patch, ranges, job id), the resolved kind, and the
   support/validity flags the process loop checks before executing
   anything. */
typedef enum
{
  TOOL_UNKNOWN,
  TOOL_TERMINAL,
  TOOL_TASK_STATE,
  TOOL_READ_FILE,
  TOOL_LIST_DIR,
  TOOL_GREP,
  TOOL_FIND_FILES,
  TOOL_SEARCH_REPLACE,
  TOOL_WRITE_FILE,
  TOOL_JOB,
  TOOL_TASK,
  TOOL_LISP,
  TOOL_MEMORY,
  TOOL_ASK_USER,
} ToolKind;

/* The job tool's action parameter: which lifecycle step the call wants.
   NONE is the memset default for a call whose action never parsed. */
typedef enum
{
  JOB_ACTION_NONE,
  JOB_ACTION_START,
  JOB_ACTION_STATUS,
  JOB_ACTION_STOP,
  JOB_ACTION_LIST,
} JobAction;

typedef struct
{
  char id[MAX_ID];
  char name[MAX_NAME];
  char command[MAX_COMMAND];
  char task_args[MAX_TASK_ARGS];
  char question[MAX_ASK_QUESTION];
  char path[PATH_MAX];
  /* read_file's array form: the whole-file reads the call named, in
     call order. path_count is 0 for the single-path form and for every
     other tool; the parser keeps the two forms exclusive. */
  char paths[MAX_READ_PATHS][PATH_MAX];
  int path_count;
  char patch[MAX_PATCH];
  char tool_args[MAX_TOOL_ARGS];
  char pattern[256];
  char glob[128];
  long offset;
  long limit;
  int job_id;
  /* The job tool's parsed action; command and job_id carry the rest. */
  JobAction job_action;
  int case_fold;
  /* grep context rows: 0 none; the engine clamps the top itself. */
  int context;
  /* find_files type filter: 0 any, 1 regular files, 2 directories. */
  int find_type;
  ToolKind kind;
  int supported;
  int valid;
  /* Set by the transport when this call's streamed name or arguments hit
     the delivery bound: the call parses, but never dispatches. */
  int overflow;
} ToolCall;

/* One file-tool outcome. `body` points at storage owned by the tool module
   and stays valid until the next call into it, so the dispatcher copies it
   into the conversation immediately. `status` carries the summary line on
   success or the full error text for the model when `failed` is set. */
typedef struct
{
  const char *body;
  size_t body_length;
  char status[PATH_MAX + 160];
  int failed;
} ToolResult;

/* One undo-journal entry: /undo's machinery. The patch text is stored
   verbatim exactly as the model sent it, and the typed op list is
   derived once, at record time, by walking that text - undo never
   re-decides what a hunk meant. `touched`, `hunks`, and `first` mirror
   the worklog entry the same patch produced, so a successful undo can
   withdraw it. */
typedef enum
{
  UNDO_EDIT,   /* swap SEARCH and REPLACE and the inverse is exact */
  UNDO_CREATE, /* empty SEARCH: the hunk created the file, so undo unlinks it */
  UNDO_INSERT  /* empty REPLACE: the hunk deleted lines, and no SEARCH/REPLACE
                  patch can express putting them back; the entry refuses */
} UndoKind;

typedef struct
{
  char path[PATH_MAX];
  UndoKind kind;
} UndoOp;

typedef struct
{
  char patch[MAX_PATCH];
  char touched[4 * PATH_MAX];
  char first[MAX_LEDGER_CMD];
  UndoOp ops[MAX_UNDO_OPS];
  size_t op_count;
  size_t hunks;
  int invertible;
} JournalEntry;

/* Every path is confined to `root` or to one of the registered extra
   roots (roots.h): it must resolve inside one of them, symlinks
   followed, regardless of --full-access. Reads and listings accept
   every root; search_replace edits stay behind the human approval
   boundary in the dispatcher and accept the read-write roots only. */
int tool_read_file (const char *root, const char *path, long offset, long limit, ToolResult *result);
/* The array form: read every path whole, sections in call order inside
   the one shared output budget, each headed by its own range status in
   the single-path shapes. A path that fails to open becomes a per-file
   Error section while the readable files still return; a path that
   resolves outside the roots refuses the whole call with the
   single-path refusal naming it. `delivered` receives one flag per
   path, 1 exactly when that path's section returned at least one row:
   the ledger pins those files alone, so a budget-exhausted section
   never reads as already-read. */
int tool_read_files (const char *root, const char *const *paths, size_t path_count,
                     ToolResult *result, unsigned char *delivered);
int tool_list_dir (const char *root, const char *path, ToolResult *result);
int tool_apply_patch (const char *root, const char *patch, ToolResult *result);
/* Build the create-form SEARCH/REPLACE envelope a write_file call rides:
   the patch engine's create path then gives the body exactly one
   trailing newline (its own terminator is kept, never doubled), refuses
   an existing file, and lands through the same
   rename-atomic save, worklog, and undo journal as any other patch.
   Returns 0 when built, -1 when PATH and CONTENT do not fit the buffer,
   1 when CONTENT contains a line that collides with a patch marker. */
int tool_write_envelope (char *buffer, size_t capacity, const char *path, const char *content);

/* /undo: revert the newest `count` journal entries by swapping each
   recorded hunk's SEARCH and REPLACE and applying the inverse through
   tool_apply_patch itself, so confinement and the rename-atomic save
   stay the patch code's, not a copy. Empty-SEARCH hunks (file creates)
   become unlinks; an entry whose patch deleted lines refuses with the
   file named. The human-facing report is written into `report`, and the
   comma-separated touched lists of the reverted entries into `paths`
   for the HUMAN UNDID user message, truncated at the bound — the
   corrected worklog pin stays the authoritative list; the return value
   counts entries fully reverted. Entries that refuse stay on the
   journal, exactly like a failed patch leaves its file alone. */
long tool_undo (const char *root, long count, char *report, size_t report_capacity, char *paths,
                size_t paths_capacity);

/* The journal rendered newest-first for /undo list; NULL when empty. */
const char *tool_undo_list (void);

/* Journal depth, for the resume banner and /undo bounds. */
size_t tool_undo_count (void);

/* Journal lifecycle, driven from msg.c: restore one _undo record from
   a saved transcript, apply one _undopop record, re-log the journal
   after a transcript rewrite, and clear it when /new starts over. */
int tool_undo_restore (const char *patch, const char *touched, const char *first, size_t hunks);
void tool_undo_restore_pop (const char *touched, size_t hunks, const char *first);
void tool_undo_relog (void);
void tool_undo_clear (void);

/* Path containment used by the tools and by patch pre-flight checks.
   tool_confine_path accepts every registered root; the writable form
   accepts the read-write roots only, and is what the write paths —
   the search_replace hunk parser, the undo unlinks, the patch
   pre-flight — call. */
int tool_confine_path (const char *root, const char *path, char *resolved, size_t capacity);
int tool_confine_writable_path (const char *root, const char *path, char *resolved, size_t capacity);
/* The refusal message every confine failure reports, including the
   search modules' (grep.c, find.c): the granted roots with their modes
   ride along, because that clause is the only guidance which survives
   context compaction. */
void tool_confine_refusal (const char *path, const char *root, char *status, size_t capacity);

/* Return 0 when every path named by the patch stays inside root; on -1
   `offender` holds the first escaping path. */
int tool_patch_confined (const char *root, const char *patch, char *offender, size_t offender_capacity);

/* Return 1 with `offender` holding the first Codex envelope marker
   line (*** Begin Patch, *** End Patch, *** Add/Update/Delete File:)
   found outside SEARCH/REPLACE blocks, so the caller can reject naming
   the envelope instead of an unresolvable path; 0 when absent. */
int tool_patch_codex_markers (const char *patch, char *offender, size_t offender_capacity);

#endif
