/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_LISP_H
#define AI_LISP_H

#include <stddef.h>

#include "def.h"

/* One Lisp-defined slash command registered by a plugin: the name the
   human types after the slash, the one-line description /plugins lists,
   the zero-argument Lisp function evaluated on invocation (it reads its
   arguments through the ai-args host function), and the plugin file that
   defined it. */
typedef struct
{
  char name[MAX_NAME];
  char description[256];
  char function[MAX_NAME];
  char source[MAX_PATH];
} LispCommand;

/* One Lisp-defined tool registered by a plugin: the name the model calls,
   the description the request schema advertises, the zero-argument Lisp
   function evaluated on each call (it reads its parameters through the
   ai-tool-arg host function), the parameter names in schema order, and
   the plugin file that defined it. */
#define MAX_LISP_TOOL_PARAMS 8

typedef struct
{
  char name[MAX_NAME];
  char description[256];
  char function[MAX_NAME];
  char parameters[MAX_LISP_TOOL_PARAMS][MAX_NAME];
  size_t parameter_count;
  char source[MAX_PATH];
} LispTool;

/* Register the ai-* host functions and the evaluation step hook (the
   agent's ESC interrupt, so a runaway handler stops safely). `root` is
   the directory the file hosts confine paths to — the workspace root
   under -C, otherwise the current directory. Called once after the
   workspace is resolved. */
void lisp_setup (const char *root, int (*interrupt) (void));

/* Load plugin sources from .agents/lisp in the working directory and
   ~/.ai/lisp at the user level, project entries winning on file-name
   clashes. A plugin that fails to load prints a warning naming the file;
   commands its earlier forms defined stay. Called once after the banner
   in every mode — interactive, ui, and one-shot alike — since one-shot
   runs are exactly where the model does tool work. */
void lisp_load_plugins (void);

/* Evaluate one -l/--load startup file. The human named it on the command
   line, so it is trusted like a typed /command: ai-send, ai-run, and
   ai-complete answer while it evaluates (approval still gates ai-run).
   Returns 0 — a file that fails to evaluate only warns — or -1 when the
   file cannot be read or is oversized, after printing the error; the
   caller treats that as a startup failure. */
int lisp_load_file (const char *path);

/* Dispatch one interactive prompt line: when it names a Lisp command
   (`/name args`), run the handler and return 1; return 0 when no Lisp
   command matches, so the line can become a prompt as before. Handler
   errors print through the usual display path; a handler's return value
   is ignored — handlers report through ai-print and ai-send. */
int lisp_dispatch_prompt (const char *prompt);

/* The command list for /plugins. */
size_t lisp_command_count (void);
const LispCommand *lisp_command_at (size_t index);

/* The tool list for request-schema generation and tool-call
   classification: a name no built-in claims but a plugin registered
   dispatches as a Lisp tool. */
size_t lisp_tool_count (void);
const LispTool *lisp_tool_at (size_t index);
int lisp_tool_exists (const char *name);

/* Run one model tool call by name: park the argument values where
   ai-tool-arg reads them, evaluate the tool's function, and return the
   handler's value as the tool result. Returns 0 on success; -1 with
   the failure text in `result` when the tool is unknown, an argument
   is unusable, or the evaluation errors. */
int lisp_run_tool (const char *name, const char *arguments, char *result, size_t result_size);

#endif
