#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "def.h"
#include "json.h"
#include "tool.h"
#include "toolcall.h"
#include "util.h"

#define MAX_SKILLS 64

static Skill skills[MAX_SKILLS];
static int skill_count;
static ToolMessageSink tool_message_sink;

void
toolcall_set_tool_message_sink (ToolMessageSink sink)
{
  tool_message_sink = sink;
}

static void
copy_skill_field (char *destination, size_t capacity, char *value)
{
  trim_spaces (value);
  strip_quotes (value);
  /* %.*s rather than %s: the precision states the same bound as the size,
     so the compiler can see the copy cannot run past the field, which
     -Wformat-truncation under -Werror demands once inlining gives it
     concrete source and destination sizes. The output is identical either
     way; snprintf truncates and terminates in both forms. */
  snprintf (destination, capacity, "%.*s", (int)(capacity - 1), value);
}

static int
read_skill (const char *base, const char *directory)
{
  char path[MAX_PATH + MAX_SKILL_NAME + 16];
  char line[1024];
  Skill *skill;
  FILE *file;
  int frontmatter = 0;

  snprintf (path, sizeof (path), "%s/%s/SKILL.md", base, directory);
  file = fopen (path, "r");
  if (file == NULL)
    return -1;
  skill = &skills[skill_count];
  memset (skill, 0, sizeof (*skill));
  strncpy (skill->name, directory, sizeof (skill->name) - 1);
  strncpy (skill->directory, directory, sizeof (skill->directory) - 1);
  strncpy (skill->base, base, sizeof (skill->base) - 1);
  while (fgets (line, sizeof (line), file) != NULL)
    {
      trim_spaces (line);
      if (strcmp (line, "---") == 0)
        {
          if (frontmatter)
            break;
          frontmatter = 1;
          continue;
        }
      if (!frontmatter)
        continue;
      if (strncmp (line, "name:", 5) == 0)
        copy_skill_field (skill->name, sizeof (skill->name), line + 5);
      else if (strncmp (line, "description:", 12) == 0)
        copy_skill_field (skill->description, sizeof (skill->description), line + 12);
    }
  fclose (file);
  return 0;
}

/* Project skills load from .agents/skills in the working directory;
   user-level skills from ~/.ai/skills apply in every project. When
   both define the same skill the project wins: skip_known drops a
   global directory name that matches an already-loaded skill's name
   or directory. */
static int
skill_defined (const char *name)
{
  int index;

  for (index = 0; index < skill_count; index++)
    if (strcmp (skills[index].name, name) == 0 || strcmp (skills[index].directory, name) == 0)
      return 1;
  return 0;
}

/* Returns how many well-formed skills were skipped because the shared
   budget was already full; the caller reports that, so a silently
   missing skill cannot go unnoticed. */
static int
load_skills_from (const char *base, int skip_known)
{
  DIR *directory = opendir (base);
  struct dirent *entry;
  int skipped = 0;

  if (directory == NULL)
    return 0;
  while ((entry = readdir (directory)) != NULL)
    {
      if (entry->d_name[0] == '.')
        continue;
      if (strlen (entry->d_name) >= MAX_SKILL_NAME)
        continue;
      if (skip_known && skill_defined (entry->d_name))
        continue;
      if (skill_count >= MAX_SKILLS)
        {
          skipped++;
          continue;
        }
      if (read_skill (base, entry->d_name) == 0)
        skill_count++;
    }
  closedir (directory);
  return skipped;
}

void
toolcall_load_skills (void)
{
  const char *home = getenv ("HOME");
  char base[MAX_PATH];
  int skipped;
  int index;

  skipped = load_skills_from (SKILLS_DIR, 0);
  if (home != NULL && home[0] != 0)
    {
      if (snprintf (base, sizeof (base), "%s/.ai/skills", home) < (int)sizeof (base))
        skipped += load_skills_from (base, 1);
    }
  if (skipped > 0)
    fprintf (stderr, "warning: %d skill%s skipped; the budget is %d\n", skipped, skipped == 1 ? "" : "s",
             MAX_SKILLS);
  for (index = 1; index < skill_count; index++)
    {
      Skill key = skills[index];
      int sorted;

      for (sorted = index - 1; sorted >= 0 && strcmp (skills[sorted].name, key.name) > 0; sorted--)
        skills[sorted + 1] = skills[sorted];
      skills[sorted + 1] = key;
    }
}

const Skill *
toolcall_find_skill (const char *name)
{
  int index;

  for (index = 0; index < skill_count; index++)
    if (strcmp (skills[index].name, name) == 0 || strcmp (skills[index].directory, name) == 0)
      return &skills[index];
  return NULL;
}

int
toolcall_skill_count (void)
{
  return skill_count;
}

const Skill *
toolcall_skill_at (int index)
{
  return &skills[index];
}

int
toolcall_append_result (const ToolCall *call, const char *content)
{
  char json[MESSAGE_SIZE];
  Buffer buffer = { json, sizeof (json), 0 };

  if (buffer_append_string (&buffer, "{\"role\":\"tool\",\"tool_call_id\":") < 0
      || append_json_text (&buffer, call->id) < 0 || buffer_append_string (&buffer, ",\"name\":") < 0
      || append_json_text (&buffer, call->name) < 0 || buffer_append_string (&buffer, ",\"content\":") < 0
      || append_json_text (&buffer, content) < 0 || buffer_append_string (&buffer, "}") < 0)
    return -1;
  return tool_message_sink (json, buffer.length);
}

int
toolcall_append_output (const ToolCall *call, const char *prefix, const char *output, size_t output_length)
{
  char content[MODEL_OUTPUT_SIZE + MAX_LINE];
  char json[MESSAGE_SIZE];
  Buffer buffer = { json, sizeof (json), 0 };
  size_t content_length;

  content_length = strlen (prefix);
  if (content_length >= sizeof (content) || output_length > sizeof (content) - content_length - 1)
    return -1;
  memcpy (content, prefix, content_length);
  memcpy (content + content_length, output, output_length);
  content[content_length + output_length] = 0;

  if (buffer_append_string (&buffer, "{\"role\":\"tool\",\"tool_call_id\":") < 0
      || append_json_text (&buffer, call->id) < 0 || buffer_append_string (&buffer, ",\"name\":") < 0
      || append_json_text (&buffer, call->name) < 0 || buffer_append_string (&buffer, ",\"content\":") < 0
      || append_json_string (&buffer, content, content_length + output_length) < 0
      || buffer_append_string (&buffer, "}") < 0)
    return -1;
  return tool_message_sink (json, buffer.length);
}

int
toolcall_append_call_arguments (Buffer *buffer, const ToolCall *call)
{
  static char arguments[6 * MAX_PATCH + 96];
  const char *key;
  const char *value;
  Buffer inner = { arguments, sizeof (arguments), 0 };

  /* Re-encode the argument keys of the called built-in tool. The arguments
     are a JSON string nested inside the message JSON, so each value is
     escaped for the argument object and the whole argument text is escaped
     again for the enclosing message string. */
  if (call->kind == TOOL_PLAN)
    {
      key = "checklist";
      value = call->checklist;
    }
  else if (call->kind == TOOL_READ_FILE || call->kind == TOOL_LIST_DIR)
    {
      key = "path";
      value = call->path;
    }
  else if (call->kind == TOOL_APPLY_PATCH)
    {
      key = "patch";
      value = call->patch;
    }
  else
    {
      key = "command";
      value = call->command;
    }
  if (buffer_append_string (&inner, "{\"") < 0 || buffer_append_string (&inner, key) < 0
      || buffer_append_string (&inner, "\":\"") < 0
      || append_json_string_body (&inner, value, strlen (value)) < 0
      || buffer_append_string (&inner, "\"") < 0)
    return -1;
  if (call->kind == TOOL_READ_FILE)
    {
      char optionals[96];

      if (snprintf (optionals, sizeof (optionals), ",\"offset\":%ld,\"limit\":%ld", call->offset, call->limit)
          >= (int)sizeof (optionals))
        return -1;
      if (buffer_append_string (&inner, optionals) < 0)
        return -1;
    }
  if (buffer_append_string (&inner, "}") < 0)
    return -1;
  return buffer_append_string (buffer, "\"") < 0
         || append_json_string_body (buffer, arguments, inner.length) < 0
         || buffer_append_string (buffer, "\"") < 0;
}

/* The tool's wire name picks its kind; an unrecognized name keeps
   TOOL_UNKNOWN so the loop can report the call as unsupported. */
static void
classify_tool_call (ToolCall *call)
{
  if (strcmp (call->name, "plan") == 0)
    call->kind = TOOL_PLAN;
  else if (strcmp (call->name, "run_terminal_command") == 0)
    call->kind = TOOL_TERMINAL;
  else if (strcmp (call->name, "read_file") == 0)
    call->kind = TOOL_READ_FILE;
  else if (strcmp (call->name, "list_dir") == 0)
    call->kind = TOOL_LIST_DIR;
  else if (strcmp (call->name, "apply_patch") == 0)
    call->kind = TOOL_APPLY_PATCH;
  else if (strcmp (call->name, "start_job") == 0)
    call->kind = TOOL_START_JOB;
  else if (strcmp (call->name, "job_status") == 0)
    call->kind = TOOL_JOB_STATUS;
  else if (strcmp (call->name, "stop_job") == 0)
    call->kind = TOOL_STOP_JOB;
  else if (strcmp (call->name, "task") == 0)
    call->kind = TOOL_TASK;
  else
    call->kind = TOOL_UNKNOWN;
  call->supported = call->kind != TOOL_UNKNOWN;
}

/* One argument parser per tool kind. Each owns the parsed argument
   object - it deletes it before returning - and sets call->valid;
   -1 is only for a value that cannot be carried at all. */
static int
parse_plan_arguments (ToolCall *call, cJSON *argument_object)
{
  const cJSON *checklist = cJSON_GetObjectItemCaseSensitive (argument_object, "checklist");

  /* A missing or oversized checklist stays visible as a rejected plan
     call instead of being replaced by a shell tool call. */
  call->valid = copy_json_string (checklist, call->checklist, sizeof (call->checklist)) == 0;
  cJSON_Delete (argument_object);
  return 0;
}

/* read_file and list_dir share the path parser; read_file alone takes
   the offset and limit. */
static int
parse_path_arguments (ToolCall *call, cJSON *argument_object)
{
  const cJSON *path = cJSON_GetObjectItemCaseSensitive (argument_object, "path");

  if (copy_json_string (path, call->path, sizeof (call->path)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  call->offset = 1;
  call->limit = 0;
  if (call->kind == TOOL_READ_FILE)
    {
      const cJSON *offset = cJSON_GetObjectItemCaseSensitive (argument_object, "offset");
      const cJSON *limit = cJSON_GetObjectItemCaseSensitive (argument_object, "limit");

      if (cJSON_IsNumber (offset))
        call->offset = (long) offset->valuedouble;
      if (call->offset < 1)
        call->offset = 1;
      if (cJSON_IsNumber (limit))
        call->limit = (long) limit->valuedouble;
      if (call->limit < 0)
        call->limit = 0;
    }
  cJSON_Delete (argument_object);
  call->valid = call->path[0] != 0;
  return 0;
}

static int
parse_patch_arguments (ToolCall *call, cJSON *argument_object)
{
  const cJSON *patch = cJSON_GetObjectItemCaseSensitive (argument_object, "patch");

  if (copy_json_string (patch, call->patch, sizeof (call->patch)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  cJSON_Delete (argument_object);
  call->valid = call->patch[0] != 0;
  return 0;
}

static int
parse_job_arguments (ToolCall *call, cJSON *argument_object)
{
  const cJSON *id = cJSON_GetObjectItemCaseSensitive (argument_object, "id");

  call->job_id = 0;
  if (cJSON_IsNumber (id))
    call->job_id = (int)id->valuedouble;
  cJSON_Delete (argument_object);
  /* job_status without an id lists every job; stop_job needs one. */
  call->valid = call->kind == TOOL_JOB_STATUS || call->job_id >= 1;
  return 0;
}

static int
parse_task_arguments (ToolCall *call, cJSON *argument_object)
{
  const cJSON *prompt = cJSON_GetObjectItemCaseSensitive (argument_object, "prompt");

  /* The prompt rides in call->command, bounded like an -exec prompt. */
  if (copy_json_string (prompt, call->command, sizeof (call->command)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  cJSON_Delete (argument_object);
  call->valid = call->command[0] != 0;
  return 0;
}

/* The terminal and job-start tools, and any unrecognized tool, all
   carry a single command string. */
static int
parse_command_arguments (ToolCall *call, cJSON *argument_object)
{
  const cJSON *command;

  command = cJSON_GetObjectItemCaseSensitive (argument_object, "command");
  if (copy_json_string (command, call->command, sizeof (call->command)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  cJSON_Delete (argument_object);
  call->valid = call->command[0] != 0;
  return 0;
}

int
toolcall_parse (const cJSON *tool_call, ToolCall *call)
{
  const cJSON *function;
  const cJSON *id;
  const cJSON *name;
  const cJSON *arguments;
  cJSON *argument_object;

  memset (call, 0, sizeof (*call));
  strcpy (call->id, "tool-0");
  strcpy (call->name, "unknown");
  call->valid = 0;
  if (!cJSON_IsObject (tool_call))
    return -1;

  id = cJSON_GetObjectItemCaseSensitive (tool_call, "id");
  if (id != NULL && copy_json_string (id, call->id, sizeof (call->id)) < 0)
    return -1;
  function = cJSON_GetObjectItemCaseSensitive (tool_call, "function");
  if (!cJSON_IsObject (function))
    return -1;

  name = cJSON_GetObjectItemCaseSensitive (function, "name");
  if (copy_json_string (name, call->name, sizeof (call->name)) < 0)
    return -1;
  classify_tool_call (call);

  arguments = cJSON_GetObjectItemCaseSensitive (function, "arguments");
  if (!cJSON_IsString (arguments))
    return -1;
  argument_object = cJSON_Parse (cJSON_GetStringValue (arguments));
  if (argument_object == NULL)
    return -1;

  if (call->kind == TOOL_PLAN)
    return parse_plan_arguments (call, argument_object);
  if (call->kind == TOOL_READ_FILE || call->kind == TOOL_LIST_DIR)
    return parse_path_arguments (call, argument_object);
  if (call->kind == TOOL_APPLY_PATCH)
    return parse_patch_arguments (call, argument_object);
  if (call->kind == TOOL_JOB_STATUS || call->kind == TOOL_STOP_JOB)
    return parse_job_arguments (call, argument_object);
  if (call->kind == TOOL_TASK)
    return parse_task_arguments (call, argument_object);
  return parse_command_arguments (call, argument_object);
}
