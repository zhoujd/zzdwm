/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "def.h"
#include "json.h"
#include "cli.h"
#include "lisp.h"
#include "tool.h"
#include "toolcall.h"
#include "util.h"

static ToolMessageSink tool_message_sink;

void
toolcall_set_tool_message_sink (ToolMessageSink sink)
{
  tool_message_sink = sink;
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

/* Close the argument text: escape the assembled inner JSON into the
   enclosing message string. Shared by every form's tail — the callers
   check < 0, so an overflow here must surface as -1, never a bare 1
   from the || chain that flows on as success. */
static int
append_wrapped_arguments (Buffer *buffer, const char *arguments, size_t length)
{
  if (buffer_append_string (buffer, "\"") < 0
      || append_json_string_body (buffer, arguments, length) < 0
      || buffer_append_string (buffer, "\"") < 0)
    return -1;
  return 0;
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
     again for the enclosing message string. The task_state and plugin tool
     arguments are already validated JSON objects, so they ride verbatim as
     the argument text instead of being rebuilt field by field. */
  if (call->kind == TOOL_TASK_STATE || call->kind == TOOL_MEMORY || call->kind == TOOL_LISP)
    {
      const char *raw = call->kind == TOOL_LISP ? call->tool_args : call->task_args;

      if (buffer_append_string (&inner, raw) < 0)
        return -1;
    }
  else
    {
      if (call->kind == TOOL_READ_FILE && call->path_count > 0)
        {
          /* The array form re-encodes as the paths array the model sent;
             offset and limit never ride it, exactly as parsed. */
          size_t index;

          if (buffer_append_string (&inner, "{\"paths\":[") < 0)
            return -1;
          for (index = 0; index < (size_t)call->path_count; index++)
            {
              if (index != 0 && buffer_append_string (&inner, ",") < 0)
                return -1;
              if (buffer_append_string (&inner, "\"") < 0
                  || append_json_string_body (&inner, call->paths[index], strlen (call->paths[index])) < 0
                  || buffer_append_string (&inner, "\"") < 0)
                return -1;
            }
          if (buffer_append_string (&inner, "]}") < 0)
            return -1;
          return append_wrapped_arguments (buffer, arguments, inner.length);
        }
      if (call->kind == TOOL_READ_FILE || call->kind == TOOL_LIST_DIR)
        {
          key = "path";
          value = call->path;
        }
      else if (call->kind == TOOL_GREP)
        {
          key = "pattern";
          value = call->pattern;
        }
      else if (call->kind == TOOL_FIND_FILES)
        {
          key = "glob";
          value = call->glob;
        }
      else if (call->kind == TOOL_WRITE_FILE)
        {
          key = "path";
          value = call->path;
        }
      else if (call->kind == TOOL_SEARCH_REPLACE)
        {
          key = "patch";
          value = call->patch;
        }
      else if (call->kind == TOOL_ASK_USER)
        {
          key = "question";
          value = call->question;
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
      if (call->kind == TOOL_GREP)
        {
          if (buffer_append_string (&inner, ",\"path\":\"") < 0
              || append_json_string_body (&inner, call->path, strlen (call->path)) < 0
              || buffer_append_string (&inner, "\"") < 0)
            return -1;
          if (call->glob[0] != 0)
            {
              if (buffer_append_string (&inner, ",\"glob\":\"") < 0
                  || append_json_string_body (&inner, call->glob, strlen (call->glob)) < 0
                  || buffer_append_string (&inner, "\"") < 0)
                return -1;
            }
          if (call->case_fold && buffer_append_string (&inner, ",\"case_fold\":true") < 0)
            return -1;
          if (call->context > 0)
            {
              char optionals[32];

              if (snprintf (optionals, sizeof (optionals), ",\"context\":%d", call->context)
                  >= (int)sizeof (optionals))
                return -1;
              if (buffer_append_string (&inner, optionals) < 0)
                return -1;
            }
        }
      if (call->kind == TOOL_FIND_FILES)
        {
          if (buffer_append_string (&inner, ",\"path\":\"") < 0
              || append_json_string_body (&inner, call->path, strlen (call->path)) < 0
              || buffer_append_string (&inner, "\"") < 0)
            return -1;
          if (call->find_type != 0
              && buffer_append_string (&inner, call->find_type == 1 ? ",\"type\":\"file\"" : ",\"type\":\"dir\"") < 0)
            return -1;
        }
      if (call->kind == TOOL_WRITE_FILE)
        {
          if (buffer_append_string (&inner, ",\"content\":\"") < 0
              || append_json_string_body (&inner, call->patch, strlen (call->patch)) < 0
              || buffer_append_string (&inner, "\"") < 0)
            return -1;
        }
      if (buffer_append_string (&inner, "}") < 0)
        return -1;
    }
  return append_wrapped_arguments (buffer, arguments, inner.length);
}

/* The tool's wire name picks its kind; a name no built-in claims but a
   plugin registered dispatches as a Lisp tool, and anything else keeps
   TOOL_UNKNOWN so the loop can report the call as unsupported. */
static void
classify_tool_call (ToolCall *call)
{
  if (strcmp (call->name, "task_state") == 0)
    call->kind = TOOL_TASK_STATE;
  else if (strcmp (call->name, "run_terminal_command") == 0)
    call->kind = TOOL_TERMINAL;
  else if (strcmp (call->name, "read_file") == 0)
    call->kind = TOOL_READ_FILE;
  else if (strcmp (call->name, "list_dir") == 0)
    call->kind = TOOL_LIST_DIR;
  else if (strcmp (call->name, "grep") == 0)
    call->kind = TOOL_GREP;
  else if (strcmp (call->name, "find_files") == 0)
    call->kind = TOOL_FIND_FILES;
  else if (strcmp (call->name, "search_replace") == 0)
    call->kind = TOOL_SEARCH_REPLACE;
  else if (strcmp (call->name, "write_file") == 0)
    call->kind = TOOL_WRITE_FILE;
  else if (strcmp (call->name, "job") == 0)
    call->kind = TOOL_JOB;
  else if (strcmp (call->name, "task") == 0)
    call->kind = TOOL_TASK;
  else if (strcmp (call->name, "memory") == 0)
    call->kind = TOOL_MEMORY;
  else if (strcmp (call->name, "ask_user") == 0)
    call->kind = TOOL_ASK_USER;
  else if (lisp_tool_exists (call->name))
    call->kind = TOOL_LISP;
  else
    call->kind = TOOL_UNKNOWN;
  call->supported = call->kind != TOOL_UNKNOWN;
}

/* One argument parser per tool kind. Each owns the parsed argument
   object - it deletes it before returning - and sets call->valid;
   -1 is only for a value that cannot be carried at all. */
/* Memory arguments ride raw like the task_state ones: memory_apply owns
   the schema and the caps, so a bad action or an oversized fact comes
   back as a tool result the model can act on instead of the generic
   malformed-arguments refusal. Only carriage is checked here. */
static int
parse_memory_arguments (ToolCall *call, cJSON *argument_object, const cJSON *raw_arguments)
{
  const char *text = cJSON_GetStringValue (raw_arguments);

  cJSON_Delete (argument_object);
  if (text == NULL)
    return -1;
  if (strlen (text) >= sizeof (call->task_args))
    {
      call->valid = 0;
      return 0;
    }
  strcpy (call->task_args, text);
  call->valid = 1;
  return 0;
}

static int
parse_task_state_arguments (ToolCall *call, cJSON *argument_object, const cJSON *raw_arguments)
{
  /* The task_state arguments ride as their raw JSON text: every rule for
     them - shape, ids, statuses, dependencies, cycles - lives in tasks.c,
     so each rejection reaches the model as a specific error result instead
     of the generic malformed-arguments reply. A raw text that cannot be
     carried at all stays -1. */
  if (copy_json_string (raw_arguments, call->task_args, sizeof (call->task_args)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  call->valid = cJSON_IsObject (argument_object);
  cJSON_Delete (argument_object);
  return 0;
}

/* A plugin tool's arguments ride raw, like task_state's: the plugin
   declares its own parameters, so their shape is its business - the run
   entry parks the text and ai-tool-arg reads the values out. */
static int
parse_lisp_arguments (ToolCall *call, cJSON *argument_object, const cJSON *raw_arguments)
{
  if (copy_json_string (raw_arguments, call->tool_args, sizeof (call->tool_args)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  call->valid = cJSON_IsObject (argument_object);
  cJSON_Delete (argument_object);
  return 0;
}

/* read_file and list_dir share the path parser; read_file alone takes
   the offset and limit. */
static int
parse_path_arguments (ToolCall *call, cJSON *argument_object)
{
  const cJSON *path = cJSON_GetObjectItemCaseSensitive (argument_object, "path");
  const cJSON *paths = cJSON_GetObjectItemCaseSensitive (argument_object, "paths");

  /* A missing or non-string path is fatal only for the single-path
     form: read_file may instead carry a paths array, so the array's
     presence defers the rejection to the shape validation below, and
     copy_json_string leaves call->path empty when it fails. */
  if (copy_json_string (path, call->path, sizeof (call->path)) < 0
      && (call->kind != TOOL_READ_FILE || !cJSON_IsArray (paths)))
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

      if (paths != NULL)
        {
          /* The array form: two to eight whole-file reads in one call,
             exclusive with path and with offset/limit — the form reads
             whole files, so a window on a member makes no sense. Every
             shape violation lands as the visible malformed-arguments
             reply the generic valid=0 path already produces. */
          const cJSON *entry;
          size_t count = 0;

          if (call->path[0] != 0 || !cJSON_IsArray (paths)
              || cJSON_IsNumber (offset) || cJSON_IsNumber (limit))
            {
              cJSON_Delete (argument_object);
              call->valid = 0;
              call->path_count = 0;
              return 0;
            }
          cJSON_ArrayForEach (entry, paths)
            {
              if (count == MAX_READ_PATHS
                  || copy_json_string (entry, call->paths[count], sizeof (call->paths[count])) < 0)
                {
                  cJSON_Delete (argument_object);
                  call->valid = 0;
                  call->path_count = 0;
                  return 0;
                }
              count++;
            }
          cJSON_Delete (argument_object);
          call->path_count = count < 2 ? 0 : (int)count;
          call->valid = call->path_count > 0;
          return 0;
        }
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

/* grep carries a pattern plus an optional path, glob, case fold, and
   context row count; a missing path means the workspace itself. An
   oversized pattern or glob fails the copy and lands as the
   malformed-arguments reply, like every other over-long field; a
   negative or non-number context reads as none, and the engine owns
   the top clamp. */
static int
parse_grep_arguments (ToolCall *call, cJSON *argument_object)
{
  const cJSON *pattern = cJSON_GetObjectItemCaseSensitive (argument_object, "pattern");
  const cJSON *path = cJSON_GetObjectItemCaseSensitive (argument_object, "path");
  const cJSON *glob = cJSON_GetObjectItemCaseSensitive (argument_object, "glob");
  const cJSON *fold = cJSON_GetObjectItemCaseSensitive (argument_object, "case_fold");
  const cJSON *context = cJSON_GetObjectItemCaseSensitive (argument_object, "context");

  if (copy_json_string (pattern, call->pattern, sizeof (call->pattern)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  strcpy (call->path, ".");
  if (path != NULL && copy_json_string (path, call->path, sizeof (call->path)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  call->glob[0] = 0;
  if (glob != NULL && copy_json_string (glob, call->glob, sizeof (call->glob)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  call->case_fold = cJSON_IsTrue (fold) ? 1 : 0;
  call->context = 0;
  if (cJSON_IsNumber (context))
    call->context = (int)context->valuedouble;
  if (call->context < 0)
    call->context = 0;
  cJSON_Delete (argument_object);
  call->valid = call->pattern[0] != 0;
  return 0;
}

/* find_files carries a required glob plus an optional path and type
   filter; an unknown type name is a bad call rather than a silent
   "any", because the model meant to narrow something. */
static int
parse_find_arguments (ToolCall *call, cJSON *argument_object)
{
  const cJSON *glob = cJSON_GetObjectItemCaseSensitive (argument_object, "glob");
  const cJSON *path = cJSON_GetObjectItemCaseSensitive (argument_object, "path");
  const cJSON *type = cJSON_GetObjectItemCaseSensitive (argument_object, "type");

  if (copy_json_string (glob, call->glob, sizeof (call->glob)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  strcpy (call->path, ".");
  if (path != NULL && copy_json_string (path, call->path, sizeof (call->path)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  call->find_type = 0;
  if (type != NULL)
    {
      char kind[16];

      if (copy_json_string (type, kind, sizeof (kind)) < 0)
        {
          cJSON_Delete (argument_object);
          return -1;
        }
      if (strcmp (kind, "file") == 0)
        call->find_type = 1;
      else if (strcmp (kind, "dir") == 0)
        call->find_type = 2;
      else
        {
          cJSON_Delete (argument_object);
          call->valid = 0;
          return 0;
        }
    }
  cJSON_Delete (argument_object);
  call->valid = call->glob[0] != 0;
  return 0;
}

/* write_file carries the path and the full body; the body rides in the
   patch field, and the marker-line guard runs in the envelope builder
   so a collision reaches the model as that builder's own error. */
static int
parse_write_arguments (ToolCall *call, cJSON *argument_object)
{
  const cJSON *path = cJSON_GetObjectItemCaseSensitive (argument_object, "path");
  const cJSON *content = cJSON_GetObjectItemCaseSensitive (argument_object, "content");

  if (copy_json_string (path, call->path, sizeof (call->path)) < 0
      || copy_json_string (content, call->patch, sizeof (call->patch)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  cJSON_Delete (argument_object);
  call->valid = call->path[0] != 0 && call->patch[0] != 0;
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
  const cJSON *action = cJSON_GetObjectItemCaseSensitive (argument_object, "action");
  const cJSON *id = cJSON_GetObjectItemCaseSensitive (argument_object, "id");
  const char *action_name = cJSON_GetStringValue (action);

  call->job_action = JOB_ACTION_NONE;
  call->job_id = 0;
  call->command[0] = 0;
  if (action_name == NULL)
    action_name = "";
  if (strcmp (action_name, "start") == 0)
    call->job_action = JOB_ACTION_START;
  else if (strcmp (action_name, "status") == 0)
    call->job_action = JOB_ACTION_STATUS;
  else if (strcmp (action_name, "stop") == 0)
    call->job_action = JOB_ACTION_STOP;
  else if (strcmp (action_name, "list") == 0)
    call->job_action = JOB_ACTION_LIST;
  if (call->job_action == JOB_ACTION_START)
    {
      const cJSON *command = cJSON_GetObjectItemCaseSensitive (argument_object, "command");

      if (copy_json_string (command, call->command, sizeof (call->command)) < 0)
        {
          cJSON_Delete (argument_object);
          return -1;
        }
    }
  if (cJSON_IsNumber (id))
    call->job_id = (int)id->valuedouble;
  cJSON_Delete (argument_object);
  /* The action decides what the call must carry: start wants a command,
     stop an id, and status only uses an id to pick one job - without one
     it lists them all, like list. A missing or unknown action, a start
     with no command, or a stop with no id is a malformed-argument error
     here, not a handler refusal. */
  call->valid = (call->job_action == JOB_ACTION_START && call->command[0] != 0)
                || call->job_action == JOB_ACTION_STATUS
                || (call->job_action == JOB_ACTION_STOP && call->job_id >= 1)
                || call->job_action == JOB_ACTION_LIST;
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

/* ask_user carries a single question, bounded by MAX_ASK_QUESTION; one
   that will not fit is uncarryable, so this reports it rather than
   truncating. */
static int
parse_ask_arguments (ToolCall *call, cJSON *argument_object)
{
  const cJSON *question = cJSON_GetObjectItemCaseSensitive (argument_object, "question");

  if (copy_json_string (question, call->question, sizeof (call->question)) < 0)
    {
      cJSON_Delete (argument_object);
      return -1;
    }
  cJSON_Delete (argument_object);
  call->valid = call->question[0] != 0;
  return 0;
}

/* The terminal, job-start, and task tools carry a single command
   string. */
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
  const cJSON *overflow;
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

  /* Transport overflow marker: the streamed name or arguments outran the
     delivery bound, so the arguments were dropped in flight. Surface that
     as one rejected call rather than the generic malformed-arguments
     refusal, and never dispatch it. */
  overflow = cJSON_GetObjectItemCaseSensitive (function, "overflow");
  if (cJSON_IsTrue (overflow))
    {
      call->overflow = 1;
      call->valid = 0;
      return 0;
    }

  /* An unknown name is unsupported whatever its arguments look like:
     parsing them as command-shaped would either fail - and ai.c's -1
     fallback rewrites the call as a malformed terminal command, hiding
     the name the model actually used - or pretend a command rode in.
     The arguments are irrelevant to the verdict, so the call skips the
     parsers, keeps its own name, and the dispatcher's unsupported-tool
     refusal names the tools that exist. */
  if (call->kind == TOOL_UNKNOWN)
    {
      call->valid = 1;
      return 0;
    }

  arguments = cJSON_GetObjectItemCaseSensitive (function, "arguments");
  if (!cJSON_IsString (arguments))
    return -1;
  argument_object = cJSON_Parse (cJSON_GetStringValue (arguments));
  if (argument_object == NULL)
    return -1;

  if (call->kind == TOOL_TASK_STATE)
    return parse_task_state_arguments (call, argument_object, arguments);
  if (call->kind == TOOL_MEMORY)
    return parse_memory_arguments (call, argument_object, arguments);
  if (call->kind == TOOL_LISP)
    {
      int rc = parse_lisp_arguments (call, argument_object, arguments);

      /* --no-lisp-tools mirrors --no-shell: stripping the plugin tools
         from the schema means a model that names one anyway is told it
         is unsupported. The flip lands after the parse on purpose - the
         lisp parser parks the raw arguments, so the call still parses
         cleanly and reaches the unsupported-tool refusal instead of the
         malformed-arguments reply. */
      if (rc == 0 && cli_no_lisp_tools ())
        {
          call->kind = TOOL_UNKNOWN;
          call->supported = 0;
        }
      return rc;
    }
  if (call->kind == TOOL_READ_FILE || call->kind == TOOL_LIST_DIR)
    return parse_path_arguments (call, argument_object);
  if (call->kind == TOOL_GREP)
    return parse_grep_arguments (call, argument_object);
  if (call->kind == TOOL_FIND_FILES)
    return parse_find_arguments (call, argument_object);
  if (call->kind == TOOL_WRITE_FILE)
    return parse_write_arguments (call, argument_object);
  if (call->kind == TOOL_SEARCH_REPLACE)
    return parse_patch_arguments (call, argument_object);
  if (call->kind == TOOL_JOB)
    return parse_job_arguments (call, argument_object);
  if (call->kind == TOOL_TASK)
    return parse_task_arguments (call, argument_object);
  if (call->kind == TOOL_ASK_USER)
    return parse_ask_arguments (call, argument_object);
  return parse_command_arguments (call, argument_object);
}
