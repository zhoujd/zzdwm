/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Tiny Lisp embedding: plugins and slash commands.

   The interpreter core is shared with MicroEMACS (tinylisp.c, compiled
   from its tree with -DAI for the 4 KiB host-result buffer). This module
   is the host binding: it registers the ai-* functions plugin code
   calls, loads .agents/lisp and ~/.ai/lisp sources at startup, and runs
   the commands they define when the human types /name at the prompt.

   The security shape mirrors the agent's own: reads are confined to the
   workspace and need no approval; shell, conversation injection, and
   model requests are only reachable while a human-typed command handler
   is running or while a --load startup file the human named on the
   command line is evaluating, and the shell path passes the same
   approval, timeout, and Landlock machinery model commands use. */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "def.h"
#include "cli.h"
#include "cJSON.h"
#include "lisp.h"
#include "msg.h"
#include "run.h"
#include "state.h"
#include "tinylisp.h"
#include "tool.h"
#include "transport.h"
#include "util.h"

#define MAX_LISP_COMMANDS 64
#define MAX_PLUGIN_FILES 64
#define MAX_PLUGIN_NAME 128
#define MAX_PLUGIN_SIZE (256 * 1024)
#define MAX_LISP_SEND (16 * 1024)
#define MAX_COMPLETE_PROMPT MAX_COMMAND
#define MAX_COMPLETE_REQUEST (MAX_COMPLETE_PROMPT * 6 + 256)

static LispCommand commands[MAX_LISP_COMMANDS];
static size_t command_count;

static char plugin_files[MAX_PLUGIN_FILES][MAX_PLUGIN_NAME];
static size_t plugin_file_count;

static char scope_root[PATH_MAX];
static char current_source[MAX_PATH];
static char current_args[MAX_COMMAND];
static int in_handler;
/* Set while a --load startup file evaluates. The file was named by the
   human on the command line, the same trust as a typed /command, so the
   effectful hosts accept it; auto-discovered plugin code cannot. */
static int in_startup_file;
static int hosts_registered;

/* Source text and evaluation result for file loads. Loads never nest —
   no host function reads a source — so plugin directories and --load
   files can share one pair of buffers. */
static char file_source[MAX_PLUGIN_SIZE];
static char file_output[TINY_LISP_HOST_RESULT_SIZE];

/* Built-in slash commands keep priority: dispatch checks them first, so
   a plugin command that shadows one could never run. Registering such a
   name is rejected here instead. */
static const char *builtin_commands[] = {
  "new",     "compact", "force",  "quiet",  "refresh", "model",
  "skills",  "skill",   "file",   "plugins", "help",   "exit",
  "quit",  "status"
};

/* Host return codes: 0 raises a Lisp error ("host command failed: <name>"),
   TINY_LISP_HOST_NIL is nil, TINY_LISP_HOST_STRING is the result buffer,
   anything else is t. */

static int
is_builtin_command (const char *name)
{
  size_t index;

  for (index = 0; index < sizeof (builtin_commands) / sizeof (builtin_commands[0]); index++)
    if (strcmp (builtin_commands[index], name) == 0)
      return 1;
  return 0;
}

/* A command name is a bare word after the slash; a function name must be
   a plain Lisp symbol so (fn) cannot smuggle another expression in. */
static int
is_plain_word (const char *text)
{
  size_t index;

  for (index = 0; text[index] != 0; index++)
    if (text[index] == '/' || isspace ((unsigned char) text[index]))
      return 0;
  return 1;
}

static int
is_symbol_name (const char *text)
{
  static const char *valid = "!#$%&*+-./:<=>?@^_~";
  size_t index;

  for (index = 0; text[index] != 0; index++)
    if (!isalnum ((unsigned char) text[index]) && strchr (valid, text[index]) == NULL)
      return 0;
  return 1;
}

static LispCommand *
find_command (const char *name)
{
  size_t index;

  for (index = 0; index < command_count; index++)
    if (strcmp (commands[index].name, name) == 0)
      return &commands[index];
  return NULL;
}

/* ai-define-command "name" "description" #'handler — the handler is a
   zero-argument function; it reads the command line's argument text
   through (ai-args). Registering again replaces the earlier entry. */
static int
host_define_command (int argc, const char *const *argv, char *result, size_t result_size)
{
  LispCommand *command;

  (void) result;
  (void) result_size;
  if (argc != 3 || argv[0][0] == 0 || strlen (argv[0]) >= sizeof (commands[0].name)
      || argv[1][0] == 0 || strlen (argv[1]) >= sizeof (commands[0].description)
      || argv[2][0] == 0 || strlen (argv[2]) >= sizeof (commands[0].function))
    return 0;
  if (!is_plain_word (argv[0]) || !is_symbol_name (argv[2]))
    return 0;
  if (is_builtin_command (argv[0]))
    return 0;

  command = find_command (argv[0]);
  if (command == NULL)
    {
      if (command_count == MAX_LISP_COMMANDS)
        return 0;
      command = &commands[command_count++];
    }
  snprintf (command->name, sizeof (command->name), "%s", argv[0]);
  snprintf (command->description, sizeof (command->description), "%s", argv[1]);
  snprintf (command->function, sizeof (command->function), "%s", argv[2]);
  snprintf (command->source, sizeof (command->source), "%s",
            current_source[0] != 0 ? current_source : "(eval)");
  return 1;
}

/* A plugin may also register tools the model calls by name, with the
   same registry shape as commands: the name the model issues, the
   description the request schema advertises, the zero-argument handler,
   and the parameter names the model fills. Registered tools are
   advertised on every request, so the cap stays well below the command
   cap. */
#define MAX_LISP_TOOLS 32
#define MAX_LISP_ARG_VALUE 4096

static LispTool tools[MAX_LISP_TOOLS];
static size_t tool_count;

/* Set while a model tool call evaluates its handler: ai-tool-arg reads
   the parked arguments and ai-run answers (its approval prompt still
   gates every command, exactly as for a /command handler). A tool call
   is model-initiated, so unlike a command handler it may not ai-send or
   ai-complete — the tool result it returns is its only channel. */
static int in_tool_handler;

/* The current call's argument values, parked by name after one cJSON
   parse; ai-tool-arg is a lookup, not a parser. */
static char tool_arg_names[MAX_LISP_TOOL_PARAMS][MAX_NAME];
static char tool_arg_values[MAX_LISP_TOOL_PARAMS][MAX_LISP_ARG_VALUE];
static size_t tool_arg_count;

/* The built-in tool names, mirroring the classification table in
   toolcall.c: classify claims these first, so a plugin registering one
   would advertise a tool that never dispatches. */
static const char *builtin_tools[] = {
  "run_terminal_command",
  "read_file",
  "list_dir",
  "grep",
  "find_files",
  "search_replace",
  "write_file",
  "task_state",
  "task",
  "job",
  "memory",
  "ask_user"
};

static int
is_builtin_tool_name (const char *name)
{
  size_t index;

  for (index = 0; index < sizeof (builtin_tools) / sizeof (builtin_tools[0]); index++)
    if (strcmp (builtin_tools[index], name) == 0)
      return 1;
  return 0;
}

static LispTool *
find_tool (const char *name)
{
  size_t index;

  for (index = 0; index < tool_count; index++)
    if (strcmp (tools[index].name, name) == 0)
      return &tools[index];
  return NULL;
}

/* ai-define-tool "name" "description" #'handler ["param"]... — register
   a tool the model can call. The handler is a zero-argument function;
   it reads each parameter through (ai-tool-arg "param"). Trailing
   string arguments name the parameters, in schema order. Registering
   again replaces the earlier entry. */
static int
host_define_tool (int argc, const char *const *argv, char *result, size_t result_size)
{
  LispTool *tool;
  size_t index;

  (void) result;
  (void) result_size;
  /* A model-invoked handler may not register tools: the model would
     otherwise grow its own toolset mid-session, advertising and then
     dispatching handlers the human never saw load. */
  if (in_tool_handler)
    {
      print_formatted ("error: ai-define-tool is only callable at load time, from a --load file, "
                       "or from a /command handler\n");
      return 0;
    }
  if (argc < 3 || (size_t) (argc - 3) > MAX_LISP_TOOL_PARAMS)
    return 0;
  if (argv[0][0] == 0 || strlen (argv[0]) >= sizeof (tools[0].name)
      || argv[1][0] == 0 || strlen (argv[1]) >= sizeof (tools[0].description)
      || argv[2][0] == 0 || strlen (argv[2]) >= sizeof (tools[0].function))
    return 0;
  if (!is_plain_word (argv[0]) || !is_symbol_name (argv[2]))
    return 0;
  for (index = 3; index < (size_t) argc; index++)
    if (argv[index][0] == 0 || strlen (argv[index]) >= sizeof (tools[0].parameters[0])
        || !is_plain_word (argv[index]))
      return 0;
  if (is_builtin_tool_name (argv[0]))
    return 0;

  tool = find_tool (argv[0]);
  if (tool == NULL)
    {
      if (tool_count == MAX_LISP_TOOLS)
        return 0;
      tool = &tools[tool_count++];
    }
  snprintf (tool->name, sizeof (tool->name), "%s", argv[0]);
  snprintf (tool->description, sizeof (tool->description), "%s", argv[1]);
  snprintf (tool->function, sizeof (tool->function), "%s", argv[2]);
  tool->parameter_count = (size_t) (argc - 3);
  for (index = 0; index < tool->parameter_count; index++)
    snprintf (tool->parameters[index], sizeof (tool->parameters[index]), "%s", argv[3 + index]);
  snprintf (tool->source, sizeof (tool->source), "%s",
            current_source[0] != 0 ? current_source : "(eval)");
  return 1;
}

/* ai-tool-arg "param" — the string the model passed for that parameter
   of the current tool call. Nil when the call left the parameter out,
   and nil outside a tool handler, so one handler body can serve both a
   /command (reading ai-args) and a tool. */
static int
host_tool_arg (int argc, const char *const *argv, char *result, size_t result_size)
{
  size_t index;

  if (argc != 1 || argv[0][0] == 0)
    return 0;
  if (!in_tool_handler)
    return TINY_LISP_HOST_NIL;
  for (index = 0; index < tool_arg_count; index++)
    if (strcmp (tool_arg_names[index], argv[0]) == 0)
      {
        snprintf (result, result_size, "%s", tool_arg_values[index]);
        return TINY_LISP_HOST_STRING;
      }
  return TINY_LISP_HOST_NIL;
}

/* ai-shell-quote "text" — single-quote-escape text so it interpolates
   into an ai-run command line as one shell word. Model-controlled
   argument text must pass through this: a raw query could otherwise
   carry `;` or `$(...)` into a command whose trusted prefix would run
   without a prompt. */
static int
host_shell_quote (int argc, const char *const *argv, char *result, size_t result_size)
{
  size_t used = 0;
  size_t index;

  if (argc != 1)
    return 0;
  /* A quote byte expands to four, plus the wrapping pair and the NUL. */
  if (strlen (argv[0]) * 4 + 3 > result_size)
    return 0;
  result[used++] = '\'';
  for (index = 0; argv[0][index] != 0; index++)
    if (argv[0][index] == '\'')
      {
        result[used++] = '\'';
        result[used++] = '\\';
        result[used++] = '\'';
        result[used++] = '\'';
      }
    else
      result[used++] = argv[0][index];
  result[used++] = '\'';
  result[used] = 0;
  return TINY_LISP_HOST_STRING;
}

size_t
lisp_tool_count (void)
{
  return tool_count;
}

const LispTool *
lisp_tool_at (size_t index)
{
  if (index >= tool_count)
    return NULL;
  return &tools[index];
}

int
lisp_tool_exists (const char *name)
{
  return find_tool (name) != NULL;
}

/* Run one model tool call. The arguments arrive as raw JSON text, like
   task_state's, so each declared parameter's string value is parked by
   name from one parse - ai-tool-arg is a lookup, not a parser - and the
   tool's function is then evaluated with the tool-handler flag set. The
   handler's return value is its only channel to the model: a tool call
   is model-initiated, so it may not ai-send or ai-complete the way a
   /command handler can. Returns 0 with the result text in `result`; -1
   with the failure text there when the tool is unknown, an argument is
   unusable, or the evaluation errors. */
int
lisp_run_tool (const char *name, const char *arguments, char *result, size_t result_size)
{
  static char output[TINY_LISP_HOST_RESULT_SIZE];
  char expression[sizeof (tools[0].function) + 4];
  LispTool *tool;
  cJSON *object;
  size_t index;
  int status;

  tool = find_tool (name);
  if (tool == NULL)
    {
      snprintf (result, result_size, "unknown Lisp tool %s", name);
      return -1;
    }
  object = cJSON_Parse (arguments);
  if (object == NULL || !cJSON_IsObject (object))
    {
      if (object != NULL)
        cJSON_Delete (object);
      snprintf (result, result_size, "tool %s arguments are not a JSON object", tool->name);
      return -1;
    }
  tool_arg_count = 0;
  for (index = 0; index < tool->parameter_count; index++)
    {
      const cJSON *value = cJSON_GetObjectItemCaseSensitive (object, tool->parameters[index]);
      const char *text;

      if (value == NULL)
        continue;
      if (!cJSON_IsString (value))
        {
          cJSON_Delete (object);
          snprintf (result, result_size, "tool %s parameter %s must be a string", tool->name,
                    tool->parameters[index]);
          return -1;
        }
      text = cJSON_GetStringValue (value);
      if (strlen (text) >= sizeof (tool_arg_values[0]))
        {
          cJSON_Delete (object);
          snprintf (result, result_size, "tool %s parameter %s is too long", tool->name,
                    tool->parameters[index]);
          return -1;
        }
      snprintf (tool_arg_names[tool_arg_count], sizeof (tool_arg_names[0]), "%s",
                tool->parameters[index]);
      snprintf (tool_arg_values[tool_arg_count], sizeof (tool_arg_values[0]), "%s", text);
      tool_arg_count++;
    }
  cJSON_Delete (object);

  snprintf (expression, sizeof (expression), "(%s)", tool->function);
  in_tool_handler = 1;
  /* The handler's value is the tool result body - data for the model,
     not lisp source - so it renders raw: a string rides back as its own
     bytes instead of the quoted, escape-laden printed form. */
  status = tiny_lisp_eval_raw (expression, output, sizeof (output));
  in_tool_handler = 0;
  tool_arg_count = 0;
  if (status == 0)
    {
      snprintf (result, result_size, "Error: tool %s: %s", tool->name, output);
      return -1;
    }
  snprintf (result, result_size, "%s", output);
  return 0;
}

/* ai-args — the argument text after /name, verbatim; empty when the
   command was typed bare or called outside a handler. */
static int
host_args (int argc, const char *const *argv, char *result, size_t result_size)
{
  (void) argv;
  if (argc != 0)
    return 0;
  snprintf (result, result_size, "%s", current_args);
  return TINY_LISP_HOST_STRING;
}

/* ai-read-file "path" [offset] [limit] — the same workspace-confined
   read the model's read_file tool uses, numbered lines included. */
static int
host_read_file (int argc, const char *const *argv, char *result, size_t result_size)
{
  ToolResult tool;
  long offset = 0;
  long limit = 0;
  size_t copy;

  if (argc < 1 || argc > 3 || argv[0][0] == 0)
    return 0;
  if (argc >= 2 && (argv[1][0] == 0 || (offset = strtol (argv[1], NULL, 10)) < 0))
    return 0;
  if (argc >= 3 && (argv[2][0] == 0 || (limit = strtol (argv[2], NULL, 10)) < 0))
    return 0;

  if (tool_read_file (scope_root, argv[0], offset, limit, &tool) < 0 || tool.failed)
    return 0;
  copy = tool.body_length < result_size - 1 ? tool.body_length : result_size - 1;
  memcpy (result, tool.body, copy);
  result[copy] = 0;
  if (copy < tool.body_length)
    snprintf (result + copy, result_size - copy, "\n[... truncated %zu of %zu bytes; narrow with offset/limit]",
              copy, tool.body_length);
  return TINY_LISP_HOST_STRING;
}

/* ai-list-dir "path" — the same workspace-confined listing the model's
   list_dir tool returns, sorted entries with type and size. */
static int
host_list_dir (int argc, const char *const *argv, char *result, size_t result_size)
{
  ToolResult tool;
  size_t copy;

  if (argc != 1 || argv[0][0] == 0)
    return 0;
  if (tool_list_dir (scope_root, argv[0], &tool) < 0 || tool.failed)
    return 0;
  copy = tool.body_length < result_size - 1 ? tool.body_length : result_size - 1;
  memcpy (result, tool.body, copy);
  result[copy] = 0;
  if (copy < tool.body_length)
    snprintf (result + copy, result_size - copy, "\n[... truncated %zu of %zu bytes]",
              copy, tool.body_length);
  return TINY_LISP_HOST_STRING;
}

/* ai-print "text" — display-escaped output for the human. */
static int
host_print (int argc, const char *const *argv, char *result, size_t result_size)
{
  (void) result;
  (void) result_size;
  if (argc != 1)
    return 0;
  print_formatted ("%s\n", argv[0]);
  return 1;
}

/* ai-send "text" — record text as conversation context the next request
   sees, tagged as human-requested Lisp output rather than a tool
   result. Only a command handler or a --load startup file may inject;
   auto-loaded plugin code cannot. */
static int
host_send (int argc, const char *const *argv, char *result, size_t result_size)
{
  static char message[MAX_LISP_SEND + 256];
  Buffer body = { message, sizeof (message), 0 };
  size_t length;
  size_t copy;

  (void) result;
  (void) result_size;
  if (argc != 1)
    return 0;
  if (!in_handler && !in_startup_file)
    {
      print_formatted ("error: ai-send is only callable from a --load file or a /command handler\n");
      return 0;
    }
  length = strlen (argv[0]);
  copy = length < MAX_LISP_SEND ? length : MAX_LISP_SEND;
  if (buffer_append_string (&body,
                            in_startup_file
                              ? "LISP PLUGIN OUTPUT (from a --load startup file the human requested,"
                                " not a tool call):\n"
                              : "LISP PLUGIN OUTPUT (from a /command the human ran, not a tool call):\n")
      < 0)
    return 0;
  if (buffer_append (&body, argv[0], copy) < 0)
    return 0;
  if (copy < length
      && buffer_append_string (&body, "\n[... truncated; the plugin sent more than the send bound]")
      < 0)
    return 0;
  if (buffer_append_string (&body, "\n") < 0)
    return 0;
  message[body.length < sizeof (message) ? body.length : sizeof (message) - 1] = 0;
  if (msg_add_text ("user", message, 0) < 0)
    {
      print_formatted ("error: ai-send: the text cannot fit in the conversation\n");
      return 0;
    }
  return 1;
}

/* ai-run "command" — the full model-command path: workspace validation,
   the allow/edit/steer/refuse/force prompt (skipped under full access),
   timeout, live output, and Landlock confinement. Output and exit status
   return to the handler as a string. A --load file, a /command handler,
   or a tool handler may call it; every path still shows the approval
   prompt unless --full-access. */
static int
host_run (int argc, const char *const *argv, char *result, size_t result_size)
{
  static char output[CAPTURE_SIZE + 1];
  ToolCall call;
  char steer[MAX_COMMAND];
  size_t output_length = 0;
  size_t dropped_length = 0;
  int execute = 0;
  int timed_out = 0;
  int status = 0;
  int written;

  if (argc != 1 || argv[0][0] == 0)
    return 0;
  if (!in_handler && !in_startup_file && !in_tool_handler)
    {
      print_formatted ("error: ai-run is only callable from a --load file, a /command handler, "
                       "or a tool handler\n");
      return 0;
    }
  if (cli_no_shell ())
    {
      print_formatted ("error: ai-run: shell commands are disabled by --no-shell\n");
      return 0;
    }
  if (cli_no_vcs () && run_git_history_command (argv[0]))
    {
      print_formatted ("error: ai-run: git commit, git tag, and git push are disabled by --no-vcs\n");
      return 0;
    }
  /* Same commit-convention gate as the terminal and job tools: it is
     default-on, so it rides ahead of the approval branch and full
     access does not waive it. */
  {
    int violation = run_commit_convention_violation (argv[0]);

    if (violation == RUN_COMMIT_CONVENTION_MERGE)
      {
        print_formatted ("error: ai-run: git merge is refused by the commit-convention gate; "
                         "land branches by rebasing, or leave the merge to the operator\n");
        return 0;
      }
    if (violation == RUN_COMMIT_CONVENTION_ATTRIBUTION)
      {
        print_formatted ("error: ai-run: attribution footers are refused by the commit-convention gate; "
                         "strip Co-Authored-By:, \"Generated with\", and the robot emoji line "
                         "from the commit message\n");
        return 0;
      }
  }

  memset (&call, 0, sizeof (call));
  snprintf (call.id, sizeof (call.id), "lisp");
  snprintf (call.name, sizeof (call.name), "ai-run");
  snprintf (call.command, sizeof (call.command), "%s", argv[0]);

  print_labeled_data ("\n[plugin requests command]: ", call.command);
  if (run_validate_workspace_command (call.command) < 0)
    {
      print_formatted ("error: ai-run: command references a path outside the workspace scope\n");
      return 0;
    }
  if (full_access)
    execute = 1;
  else if (run_command_decision (&call, &execute, steer, sizeof (steer)) < 0)
    {
      print_formatted ("[plugin command dropped: the approval ended without a decision]\n");
      return 0;
    }
  if (!execute)
    {
      snprintf (result, result_size, "refused%s", steer[0] != 0 ? " (steering supplied)" : "");
      return TINY_LISP_HOST_STRING;
    }

  if (run_command (call.command, output, CAPTURE_SIZE, &output_length, &dropped_length, &status,
                   &timed_out)
      < 0)
    {
      print_formatted ("error: ai-run: cannot run command: %s\n", strerror (errno));
      return 0;
    }
  /* The handler gets a bounded tail; the full bounded capture already
     streamed to the terminal live, exactly as model commands do. */
  {
    size_t tail = result_size - 128;
    size_t start = output_length > tail ? output_length - tail : 0;

    written = snprintf (result, result_size, "[command %s] exit status %d.\n%s",
                        timed_out ? "timed out" : "completed", status,
                        dropped_length > 0 || start != 0 ? "[output tail]\n" : "");
    if (written < 0 || (size_t) written >= result_size)
      return 0;
    memcpy (result + written, output + start, output_length - start);
    result[written + output_length - start] = 0;
  }
  return TINY_LISP_HOST_STRING;
}

/* ai-complete "prompt" — one buffered, single-attempt completion request
   to the configured endpoint, the same request shape the internal
   summarize/compaction call uses. Only a command handler may call it. */
static int
host_complete (int argc, const char *const *argv, char *result, size_t result_size)
{
  static char request[MAX_COMPLETE_REQUEST];
  static char reply[MAX_RESPONSE];
  const char *response = NULL;
  Buffer body = { request, sizeof (request), 0 };
  const cJSON *choices;
  const cJSON *message;
  const cJSON *content;
  cJSON *parsed;
  int transient = 0;
  int retry_after = 0;
  size_t length;

  if (argc != 1 || argv[0][0] == 0)
    return 0;
  if (strlen (argv[0]) >= MAX_COMPLETE_PROMPT)
    {
      print_formatted ("error: ai-complete: the prompt must be shorter than %d bytes\n", MAX_COMPLETE_PROMPT);
      return 0;
    }
  if (!in_handler && !in_startup_file)
    {
      print_formatted ("error: ai-complete is only callable from a --load file or a /command handler\n");
      return 0;
    }

  if (buffer_append_string (&body, "{\"model\":") < 0
      || append_json_text (&body, msg_model_name ()) < 0
      || buffer_append_string (&body, ",\"messages\":[{\"role\":\"user\",\"content\":") < 0
      || append_json_text (&body, argv[0]) < 0
      || buffer_append_string (&body, "}]}") < 0)
    return 0;

  if (transport_post_endpoint_once (request, body.length, &response, reply, &transient, &retry_after,
                                    1)
      < 0)
    {
      print_formatted ("error: ai-complete: the endpoint request failed\n");
      return 0;
    }
  parsed = cJSON_Parse (response);
  if (parsed == NULL)
    {
      print_formatted ("error: ai-complete: the endpoint reply could not be parsed\n");
      return 0;
    }
  msg_record_usage (parsed);
  choices = cJSON_GetObjectItemCaseSensitive (parsed, "choices");
  message = cJSON_GetObjectItemCaseSensitive (cJSON_GetArrayItem (choices, 0), "message");
  content = cJSON_GetObjectItemCaseSensitive (message, "content");
  if (!cJSON_IsString (content))
    {
      cJSON_Delete (parsed);
      print_formatted ("error: ai-complete: the endpoint reply carries no answer text\n");
      return 0;
    }
  length = strlen (content->valuestring);
  if (length >= result_size)
    length = result_size - 1;
  memcpy (result, content->valuestring, length);
  result[length] = 0;
  cJSON_Delete (parsed);
  return TINY_LISP_HOST_STRING;
}

/* ai-getenv "NAME" — configuration by environment; nil when unset. */
static int
host_getenv (int argc, const char *const *argv, char *result, size_t result_size)
{
  const char *value;

  if (argc != 1 || argv[0][0] == 0)
    return 0;
  value = getenv (argv[0]);
  if (value == NULL)
    return TINY_LISP_HOST_NIL;
  snprintf (result, result_size, "%s", value);
  return TINY_LISP_HOST_STRING;
}

/* ai-json — the JSON bridge's print half: parse the text with the
   vendored cJSON and render it as S-expression source, the form read
   accepts.  Objects become alists of ("key" . value) pairs, arrays
   become lists, true becomes t, false and null become nil, and
   numbers and strings become themselves.  The host ABI carries
   strings, so the round trip is read-of-print — two steps, but each
   is trivial.  Unparseable text, a cJSON type the mapping does not
   carry, or output past the host result bound fails the host call,
   which the evaluator reports as an error. */
typedef struct JsonBuffer {
  char *data;
  size_t length, capacity;
} JsonBuffer;

static int
json_buffer_putc (JsonBuffer *buffer, char ch)
{
  if (buffer->length + 1 >= buffer->capacity) {
    char *data = realloc (buffer->data, buffer->capacity * 2 + 256);

    if (data == NULL)
      return 0;
    buffer->data = data;
    buffer->capacity = buffer->capacity * 2 + 256;
  }
  buffer->data[buffer->length++] = ch;
  buffer->data[buffer->length] = 0;
  return 1;
}

static int
json_puts (JsonBuffer *buffer, const char *string)
{
  for (const char *scan = string; *scan != 0; ++scan)
    if (!json_buffer_putc (buffer, *scan))
      return 0;
  return 1;
}

/* The readable-string rules writeObject applies, so strings round
   trip through read with quotes, tabs, newlines, and backslashes
   intact. */
static int
json_escape (JsonBuffer *buffer, const char *string)
{
  static const char specials[] = "\"\t\r\n\\";
  static const char *const escaped[] = {
    "\\\"", "\\t", "\\r", "\\n", "\\\\"
  };
  const char *special;

  for (const char *scan = string; *scan != 0; ++scan) {
    special = strchr (specials, *scan);
    if (special == NULL) {
      if (!json_buffer_putc (buffer, *scan))
        return 0;
    } else if (!json_puts (buffer, escaped[special - specials]))
      return 0;
  }
  return 1;
}

static int
json_write (JsonBuffer *buffer, const cJSON *item)
{
  char number[64];

  if (cJSON_IsTrue (item))
    return json_puts (buffer, "t");
  if (cJSON_IsFalse (item) || cJSON_IsNull (item))
    return json_puts (buffer, "nil");
  if (cJSON_IsString (item)) {
    if (!json_buffer_putc (buffer, '"'))
      return 0;
    if (!json_escape (buffer, item->valuestring != NULL
                      ? item->valuestring : ""))
      return 0;
    return json_buffer_putc (buffer, '"');
  }
  if (cJSON_IsNumber (item)) {
    snprintf (number, sizeof (number), "%g", item->valuedouble);
    return json_puts (buffer, number);
  }
  if (cJSON_IsObject (item) || cJSON_IsArray (item)) {
    int object = cJSON_IsObject (item);
    int first = 1;

    if (!json_buffer_putc (buffer, '('))
      return 0;
    for (const cJSON *child = item->child; child != NULL;
         child = child->next) {
      if (!first && !json_buffer_putc (buffer, ' '))
        return 0;
      first = 0;
      /* An object entry prints as its own ("key" . value) pair, so the
         whole object reads back as an association list; an array stays
         a flat list of its elements. */
      if (object) {
        if (!json_buffer_putc (buffer, '('))
          return 0;
        if (!json_buffer_putc (buffer, '"'))
          return 0;
        if (!json_escape (buffer, child->string != NULL
                          ? child->string : ""))
          return 0;
        if (!json_puts (buffer, "\" . "))
          return 0;
        if (!json_write (buffer, child))
          return 0;
        if (!json_buffer_putc (buffer, ')'))
          return 0;
      } else if (!json_write (buffer, child))
        return 0;
    }
    return json_buffer_putc (buffer, ')');
  }
  return 0;
}

static int
host_json (int argc, const char *const *argv, char *result, size_t result_size)
{
  JsonBuffer buffer = { NULL, 0, 0 };
  cJSON *root;
  int ok;

  if (argc != 1)
    return 0;
  root = cJSON_Parse (argv[0]);
  if (root == NULL)
    return 0;
  ok = json_write (&buffer, root);
  cJSON_Delete (root);
  if (!ok || buffer.data == NULL || buffer.length >= result_size)
    ok = 0;
  else
    snprintf (result, result_size, "%s", buffer.data);
  free (buffer.data);
  return ok ? TINY_LISP_HOST_STRING : 0;
}

/* %host-provide — the standard library's (provide ...) calls this; the
   agent has no module system, so it acknowledges and moves on. */
static int
host_provide (int argc, const char *const *argv, char *result, size_t result_size)
{
  (void) argv;
  (void) result;
  (void) result_size;
  return argc == 1 ? 1 : 0;
}

static const struct
{
  const char *name;
  int (*eval) (int argc, const char *const *argv, char *result, size_t result_size);
} hosts[] = {
  {"ai-define-command", host_define_command},
  {"ai-define-tool", host_define_tool},
  {"ai-args", host_args},
  {"ai-tool-arg", host_tool_arg},
  {"ai-shell-quote", host_shell_quote},
  {"ai-read-file", host_read_file},
  {"ai-list-dir", host_list_dir},
  {"ai-print", host_print},
  {"ai-send", host_send},
  {"ai-run", host_run},
  {"ai-complete", host_complete},
  {"ai-getenv", host_getenv},
  {"ai-json", host_json},
  {"%host-provide", host_provide},
};

void
lisp_setup (const char *root, int (*interrupt) (void))
{
  size_t index;

  snprintf (scope_root, sizeof (scope_root), "%s", root != NULL ? root : ".");
  if (!hosts_registered)
    {
      for (index = 0; index < sizeof (hosts) / sizeof (hosts[0]); index++)
        tiny_lisp_define_host (hosts[index].name, hosts[index].eval);
      hosts_registered = 1;
    }
  if (interrupt != NULL)
    tiny_lisp_set_step_hook (interrupt);
}

/* Run one registered command: (handler) with the argument text parked
   for (ai-args). The handler's return value is ignored by design —
   handlers report through ai-print for the human and ai-send for the
   model — while an evaluation error prints with the command's name. */
static void
run_lisp_command (const LispCommand *command, const char *args)
{
  static char output[TINY_LISP_HOST_RESULT_SIZE];
  char expression[sizeof (commands[0].function) + 4];
  int status;

  snprintf (expression, sizeof (expression), "(%s)", command->function);
  {
    size_t args_length = strlen (args);

    if (args_length >= sizeof (current_args))
      args_length = sizeof (current_args) - 1;
    memcpy (current_args, args, args_length);
    current_args[args_length] = 0;
  }
  in_handler = 1;
  status = tiny_lisp_eval (expression, output, sizeof (output));
  in_handler = 0;
  current_args[0] = 0;
  if (status == 0)
    print_formatted ("error: /%s: %s\n", command->name, output);
}

int
lisp_dispatch_prompt (const char *prompt)
{
  char name[sizeof (commands[0].name)];
  const char *args;
  const LispCommand *command;
  size_t length = 0;

  if (prompt == NULL || prompt[0] != '/')
    return 0;
  while (prompt[1 + length] != 0 && prompt[1 + length] != ' ' && prompt[1 + length] != '\t')
    {
      if (length + 1 >= sizeof (name))
        return 0;
      name[length] = prompt[1 + length];
      length++;
    }
  if (length == 0)
    return 0;
  name[length] = 0;

  command = find_command (name);
  if (command == NULL)
    return 0;
  args = prompt + 1 + length;
  while (*args == ' ' || *args == '\t')
    args++;
  run_lisp_command (command, args);
  return 1;
}

size_t
lisp_command_count (void)
{
  return command_count;
}

const LispCommand *
lisp_command_at (size_t index)
{
  return &commands[index];
}

/* Plugin loading: .agents/lisp in the working directory first, then
   ~/.ai/lisp, a user-level file whose name a project plugin already uses
   is skipped. Files are read whole (bounded) and evaluated in sorted
   name order; one that fails leaves a warning and its earlier commands
   stay — a broken plugin never costs the session. */
static int
plugin_extension (const char *name)
{
  size_t length = strlen (name);

  if (length >= 2 && strcmp (name + length - 2, ".l") == 0)
    return 1;
  if (length >= 5 && strcmp (name + length - 5, ".lisp") == 0)
    return 1;
  if (length >= 4 && strcmp (name + length - 4, ".mel") == 0)
    return 1;
  return 0;
}

static int
plugin_already_loaded (const char *name)
{
  size_t index;

  for (index = 0; index < plugin_file_count; index++)
    if (strcmp (plugin_files[index], name) == 0)
      return 1;
  return 0;
}

static void
set_current_source (const char *path)
{
  size_t path_length = strlen (path);

  if (path_length >= sizeof (current_source))
    path_length = sizeof (current_source) - 1;
  memcpy (current_source, path, path_length);
  current_source[path_length] = 0;
}

static void
load_plugin_file (const char *base, const char *name)
{
  char path[MAX_PATH + MAX_PLUGIN_NAME + 4];
  FILE *file;
  size_t read;

  if (plugin_file_count >= MAX_PLUGIN_FILES)
    return;
  if (snprintf (path, sizeof (path), "%s/%s", base, name) >= (int) sizeof (path))
    return;
  file = fopen (path, "rb");
  if (file == NULL)
    {
      print_formatted ("warning: plugin %s cannot be opened: %s\n", path, strerror (errno));
      return;
    }
  read = fread (file_source, 1, sizeof (file_source) - 1, file);
  if (ferror (file))
    {
      print_formatted ("warning: plugin %s cannot be read: %s\n", path, strerror (errno));
      fclose (file);
      return;
    }
  fclose (file);
  if (read == sizeof (file_source) - 1)
    {
      print_formatted ("warning: plugin %s exceeds the %d byte budget and was skipped\n", path,
                       MAX_PLUGIN_SIZE);
      return;
    }
  file_source[read] = 0;

  {
    size_t name_length = strlen (name);

    if (name_length >= sizeof (plugin_files[0]))
      return;
    memcpy (plugin_files[plugin_file_count], name, name_length + 1);
  }
  plugin_file_count++;
  set_current_source (path);
  if (tiny_lisp_eval_source (file_source, file_output, sizeof (file_output)) == 0)
    print_formatted ("warning: plugin %s: %s\n", path, file_output);
  current_source[0] = 0;
}

/* One --load startup file: the human named it on the command line, so
   unlike an auto-discovered plugin it evaluates with the effectful
   hosts unlocked (ai-run still passes the approval gate) and an
   unreadable file is an error the caller acts on rather than a warning.
   A file that fails to evaluate only warns — a broken startup file
   never blocks the agent, same as a broken plugin. */
int
lisp_load_file (const char *path)
{
  FILE *file;
  size_t read;
  int status;

  file = fopen (path, "rb");
  if (file == NULL)
    {
      print_formatted ("error: cannot open %s: %s\n", path, strerror (errno));
      return -1;
    }
  read = fread (file_source, 1, sizeof (file_source) - 1, file);
  if (ferror (file))
    {
      print_formatted ("error: cannot read %s: %s\n", path, strerror (errno));
      fclose (file);
      return -1;
    }
  fclose (file);
  if (read == sizeof (file_source) - 1)
    {
      print_formatted ("error: %s exceeds the %d byte budget\n", path, MAX_PLUGIN_SIZE);
      return -1;
    }
  file_source[read] = 0;
  set_current_source (path);
  in_startup_file = 1;
  status = tiny_lisp_eval_source (file_source, file_output, sizeof (file_output));
  in_startup_file = 0;
  current_source[0] = 0;
  if (status == 0)
    print_formatted ("warning: %s: %s\n", path, file_output);
  return 0;
}

static int
load_plugins_from (const char *base, int skip_known)
{
  static char names[MAX_PLUGIN_FILES][MAX_PLUGIN_NAME];
  size_t count = 0;
  size_t skipped = 0;
  struct dirent *entry;
  DIR *directory;
  size_t index;
  size_t sorted;

  directory = opendir (base);
  if (directory == NULL)
    return 0;
  while ((entry = readdir (directory)) != NULL)
    {
      size_t entry_length;

      if (!plugin_extension (entry->d_name) || strcmp (entry->d_name, ".") == 0
          || strcmp (entry->d_name, "..") == 0)
        continue;
      entry_length = strlen (entry->d_name);
      if (entry_length >= sizeof (names[0]))
        continue;
      if (count == MAX_PLUGIN_FILES)
        {
          skipped++;
          continue;
        }
      memcpy (names[count], entry->d_name, entry_length + 1);
      count++;
    }
  closedir (directory);

  /* Sorted order, the same determinism the skills loader keeps. */
  for (index = 1; index < count; index++)
    {
      char key[MAX_PLUGIN_NAME];

      snprintf (key, sizeof (key), "%s", names[index]);
      for (sorted = index; sorted > 0 && strcmp (names[sorted - 1], key) > 0; sorted--)
        /* memmove, not snprintf: gcc 12 flags the row copy as an
           overlapping restrict violation even though the rows are
           distinct, and a full-row move keeps each string intact. */
        memmove (names[sorted], names[sorted - 1], sizeof (names[0]));
      snprintf (names[sorted], sizeof (names[0]), "%s", key);
    }

  for (index = 0; index < count; index++)
    {
      if (skip_known && plugin_already_loaded (names[index]))
        continue;
      if (plugin_file_count >= MAX_PLUGIN_FILES)
        {
          skipped++;
          break;
        }
      load_plugin_file (base, names[index]);
    }
  if (skipped > 0)
    print_formatted ("warning: %zu plugin(s) skipped; the budget is %d\n", skipped, MAX_PLUGIN_FILES);
  return (int) count;
}

void
lisp_load_plugins (void)
{
  const char *home;
  char base[MAX_PATH + 16];

  load_plugins_from (".agents/lisp", 0);
  home = getenv ("HOME");
  if (home != NULL && snprintf (base, sizeof (base), "%s/.ai/lisp", home) < (int) sizeof (base))
    load_plugins_from (base, 1);
}
