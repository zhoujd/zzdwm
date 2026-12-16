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
  TOOL_APPLY_PATCH,
  TOOL_START_JOB,
  TOOL_JOB_STATUS,
  TOOL_STOP_JOB,
  TOOL_TASK,
  TOOL_LISP,
  TOOL_MEMORY,
  TOOL_ASK_USER,
} ToolKind;

typedef struct
{
  char id[MAX_ID];
  char name[MAX_NAME];
  char command[MAX_COMMAND];
  char task_args[MAX_TASK_ARGS];
  char question[MAX_ASK_QUESTION];
  char path[PATH_MAX];
  char patch[MAX_PATCH];
  char tool_args[MAX_TOOL_ARGS];
  long offset;
  long limit;
  int job_id;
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

/* Every path is confined to `root`: it must resolve inside it, symlinks
   followed, regardless of --full-access. Reads and listings need no
   approval; search_replace edits stay behind the human approval boundary
   in the dispatcher. */
int tool_read_file (const char *root, const char *path, long offset, long limit, ToolResult *result);
int tool_list_dir (const char *root, const char *path, ToolResult *result);
int tool_apply_patch (const char *root, const char *patch, ToolResult *result);

/* Path containment used by the tools and by patch pre-flight checks. */
int tool_confine_path (const char *root, const char *path, char *resolved, size_t capacity);

/* Return 0 when every path named by the patch stays inside root; on -1
   `offender` holds the first escaping path. */
int tool_patch_confined (const char *root, const char *patch, char *offender, size_t offender_capacity);

/* Return 1 with `offender` holding the first Codex envelope marker
   line (*** Begin Patch, *** End Patch, *** Add/Update/Delete File:)
   found outside SEARCH/REPLACE blocks, so the caller can reject naming
   the envelope instead of an unresolvable path; 0 when absent. */
int tool_patch_codex_markers (const char *patch, char *offender, size_t offender_capacity);

#endif
