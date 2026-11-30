#ifndef AI_RUN_H
#define AI_RUN_H

#include <stddef.h>

#include "tool.h"

/* Command execution and the intervention decisions: forked /bin/sh runs
   with tail-bounded capture, subagent task re-execs, workspace-command
   validation, the allow/edit/steer/refuse/quit and force prompts, and
   post-execution steering. The execution scoping state (workspace, timeout,
   Landlock, shell-direct) is module-private.

   The intervention modes are load-bearing guardrails; this module moves
   them without reshaping them. Their steering text enters the
   conversation through the registered message sink, and their answers
   come through the steering module's interactive readers. */

/* Configuration, each called once before the first execution:
   run_set_workspace from ai_main after the workspace is resolved (a NULL
   directory means no scoping), run_set_timeout and run_set_landlock from
   configure_environment. */
void run_set_workspace (const char *directory, const char *root);
void run_set_timeout (int seconds);
void run_set_landlock (int enabled);

/* Where a completed shell-mode `!` command's conversation record lands;
   registered once from ai_main. Returns 0, or -1 when the conversation
   cannot hold the message. */
typedef int (*RunMessageSink) (const char *message);
void run_set_message_sink (RunMessageSink sink);

/* Whether a shell-mode `!` command is currently running (such commands
   skip workspace scoping and Landlock, since the human typed them). */
int run_shell_direct (void);

/* Run `command` through /bin/sh, streaming its output live (with the
   live-steering window) and keeping a tail-bounded capture in `output`
   (capacity bytes). Returns 0 with the exit status in *exit_status and
   *timed_out set after the configured timeout (which also sets the
   process's exit status), or -1 when the run could not start. */
int run_command (const char *command, char *output, size_t capacity, size_t *output_length, size_t *dropped_length,
                 int *exit_status, int *timed_out);

/* Re-exec this binary as a one-shot subagent for `prompt` and capture its
   output the same way; the child inherits the AI_* environment plus
   AI_SUBAGENT=1. A timeout never sets the parent's exit status. */
int run_task (const char *prompt, char *output, size_t capacity, size_t *output_length, size_t *dropped_length,
              int *exit_status, int *timed_out);

/* Return 0 when `command` stays inside the workspace scope (or no scope
   is set), or -1 after printing the block reason. */
int run_validate_workspace_command (const char *command);

/* The intervention decisions. Each prompts until it has a usable answer:
   on success *run says whether the action proceeds and `steer` holds any
   supplied steering text; -1 means the human chose quit. An 'f'orce
   answer grants full access for the rest of the run. */
int run_command_decision (ToolCall *call, int *run, char *steer, size_t steer_capacity);
int run_patch_decision (int *run, char *steer, size_t steer_capacity);
int run_stop_decision (int *run, char *steer, size_t steer_capacity);

/* Offer steering between command execution and the next AI request
   (skipped under full access). Returns 0, or -1 on quit. */
int run_post_execution_steer (char *steer, size_t capacity);

/* Shell mode: run the `!`-line directly and record it in the conversation
   through the message sink. */
void run_shell_prompt (char *command);

#endif
