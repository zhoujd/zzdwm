/* SPDX-License-Identifier: GPL-3.0-or-later */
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

/* Fan-out subagent delegation: the task calls of one response re-exec
   this binary as one-shot subagents, several at once (the table size
   caps the concurrency). Each child inherits the AI_* environment plus
   AI_SUBAGENT=1; a timeout never sets the parent's exit status.
   run_task_spawn starts one (0) or reports it could not start (-1);
   run_task_wait hands one finished result back at a time, in call
   order (1) or reports that none remain (0), appending nothing itself;
   *transcript names that child's reserved transcript file, or NULL
   when the delegation ran without one.
   Callers drain before the next AI request and whenever the table is
   full, so a delegation is never refused for lack of a slot. */
int run_task_spawn (ToolCall *call, const char *prompt);
int run_task_wait (ToolCall **call, char *output, size_t capacity, size_t *output_length,
                   size_t *dropped_length, int *exit_status, int *timed_out, const char **transcript);
int run_task_slots_free (void);
int run_task_pending (void);

/* The round failed or the human quit: stop and reap every live
   subagent so none outlives it. */
void run_task_cancel (void);

/* Return 0 when `command` stays inside the workspace scope (or no scope
   is set), or -1 after printing the block reason. */
int run_validate_workspace_command (const char *command);

/* Nonzero when `command` is a git-history mutation the --no-vcs guard
   refuses (a "git" token with commit, tag, or push later in the same
   command). Pure matcher: the callers own the refusal text. */
int run_git_history_command (const char *command);

/* The staged summary shown above a commit approval: run the read-only
   `git diff --cached --stat` quietly (no steering window, no output
   rows) and fill `buffer` with the stat's last line plus the command
   that produced it, or leave it empty when git is absent, the
   directory is not a repository, or nothing is staged. */
void run_commit_stat_line (char *buffer, size_t capacity);

/* The commit-convention gate's verdicts. The gate is default-on and
   full access does not waive it; --no-vcs stays a superset. */
#define RUN_COMMIT_CONVENTION_OK           0
#define RUN_COMMIT_CONVENTION_MERGE        1
#define RUN_COMMIT_CONVENTION_ATTRIBUTION  2

/* The commit-convention gate's matcher: RUN_COMMIT_CONVENTION_OK when
   `command` obeys the repo's landing conventions,
   RUN_COMMIT_CONVENTION_MERGE when a git token is followed by merge,
   and RUN_COMMIT_CONVENTION_ATTRIBUTION when a git commit in the
   command would carry an attribution footer (Co-Authored-By:,
   "Generated with", a robot emoji line). Pure matcher: the callers
   own the refusal text. */
int run_commit_convention_violation (const char *command);

/* The landing tally: run_landing_note counts one history command the
   run executed past the approval boundary (terminal commands that
   exited zero, jobs that spawned), and run_landing_report prints the
   one [landing] line — once, from whichever exit path reaches it. */
void run_landing_note (const char *command);
void run_landing_report (void);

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
