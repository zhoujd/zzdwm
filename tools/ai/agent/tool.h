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

#define MAX_PATCH (64 * 1024)
#define MAX_PATCHABLE_FILE (1024 * 1024)
#define TOOL_OUTPUT_SIZE (64 * 1024)
#define MAX_SKILL_NAME 64
#define MAX_SKILL_DESC 512
#define MAX_SKILL_BODY 4096
#define SKILLS_DIR ".agents/skills"

/* One tool call as the model issued it: identity, the parsed fields the
   dispatcher fills in (command, checklist, path, patch, ranges, job id),
   the resolved kind, and the support/validity flags the process loop
   checks before executing anything. */
typedef enum
{
  TOOL_UNKNOWN,
  TOOL_TERMINAL,
  TOOL_PLAN,
  TOOL_READ_FILE,
  TOOL_LIST_DIR,
  TOOL_APPLY_PATCH,
  TOOL_START_JOB,
  TOOL_JOB_STATUS,
  TOOL_STOP_JOB,
  TOOL_TASK,
} ToolKind;

typedef struct
{
  char id[MAX_ID];
  char name[MAX_NAME];
  char command[MAX_COMMAND];
  char checklist[MAX_PLAN];
  char path[PATH_MAX];
  char patch[MAX_PATCH];
  long offset;
  long limit;
  int job_id;
  ToolKind kind;
  int supported;
  int valid;
} ToolCall;

/* One skills-catalog entry: the name and description read from the
   SKILL.md frontmatter, the directory it was loaded from, and the base
   it lives under (the project's .agents/skills or the user's
   ~/.ai/skills). The catalog itself stays behind toolcall.c's lookups. */
typedef struct
{
  char name[MAX_SKILL_NAME];
  char description[MAX_SKILL_DESC];
  char directory[MAX_SKILL_NAME];
  char base[MAX_PATH];
} Skill;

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
   approval; apply_patch edits stay behind the human approval boundary in
   the dispatcher. */
int tool_read_file (const char *root, const char *path, long offset, long limit, ToolResult *result);
int tool_list_dir (const char *root, const char *path, ToolResult *result);
int tool_apply_patch (const char *root, const char *patch, ToolResult *result);

/* Path containment used by the tools and by patch pre-flight checks. */
int tool_confine_path (const char *root, const char *path, char *resolved, size_t capacity);

/* Return 0 when every path named by the patch stays inside root; on -1
   `offender` holds the first escaping path. */
int tool_patch_confined (const char *root, const char *patch, char *offender, size_t offender_capacity);

#endif
