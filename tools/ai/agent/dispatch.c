/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "cli.h"
#include "def.h"
#include "dispatch.h"
#include "find.h"
#include "grep.h"
#include "jobs.h"
#include "lisp.h"
#include "memory.h"
#include "msg.h"
#include "roots.h"
#include "run.h"
#include "session.h"
#include "state.h"
#include "steering.h"
#include "tasks.h"
#include "tool.h"
#include "toolcall.h"
#include "util.h"

/* Run configuration copied once at setup and live-updated on /ask:
   ai.c owns the originals (environment parsing, flag handling, the
   banner, build_request's schema gates) and pushes the values here,
   so the handlers never reach back through an extern. */
static int command_timeout = 600;
static int landlock_enabled = 1;
static int subagent_depth;
static int ask_user_enabled = 1;

/* Successful search_replace and write_file calls this turn. The
   round-budget ladder in ai.c reads it through
   dispatch_patches_applied, the conversation reset and each turn's
   start clear it through dispatch_reset_patches, and the working
   indicators print it as the patch segment. */
static int patches_applied;

/* The wrap-up window's gate: the ladder in ai.c raises it when the
   window enters, and the dispatcher then refuses the gated tools above
   the handlers — one check, every path. Two flavors share the door:
   the rescue gate (1) refuses the exploration tools until the first
   edit lands — the model has read enough, and the edit tools stay live
   so the escape route never closes — while the closing gate (2)
   refuses the mutating and shell tools once the turn's remaining
   requests cannot read a result. */
static int wrapup_mode;

/* ai.c's line-aware steering drain, registered once at setup: queued
   live lines join the dispatch blob through it, with /btw command
   lines executed at this break instead of shipped to the model. */
static DispatchSteeringDrain steering_drain;

void
dispatch_configure (int timeout, int landlock, int subagent)
{
  command_timeout = timeout;
  landlock_enabled = landlock;
  subagent_depth = subagent;
  /* The external search engines, when AI_SEARCH_ENGINE opts in, run
     under the same command timeout every spawned program gets. */
  tool_set_search_timeout (timeout);
}

void
dispatch_set_ask_enabled (int enabled)
{
  ask_user_enabled = enabled;
}

void
dispatch_set_steering_drain (DispatchSteeringDrain drain)
{
  steering_drain = drain;
}

void
dispatch_reset_patches (void)
{
  patches_applied = 0;
}

int
dispatch_patches_applied (void)
{
  return patches_applied;
}

void
dispatch_set_wrapup_window (int mode)
{
  wrapup_mode = mode;
}

/* Read the last `capacity` bytes of a job log for job status; bytes
   before that are counted as dropped so the model knows the tail rule. */
static size_t
read_log_tail (const char *path, char *buffer, size_t capacity, size_t *dropped)
{
  FILE *log = fopen (path, "rb");
  long size;
  size_t got = 0;

  *dropped = 0;
  if (log == NULL)
    return 0;
  if (fseek (log, 0, SEEK_END) == 0)
    {
      size = ftell (log);
      if (size > (long)capacity)
        {
          *dropped = (size_t)size - capacity;
          fseek (log, - (long)capacity, SEEK_END);
        }
      else
        fseek (log, 0, SEEK_SET);
      got = fread (buffer, 1, capacity, log);
    }
  fclose (log);
  return got;
}

static int
append_bounded_output (const ToolCall *call, const char *prefix, const char *output, size_t output_length,
                       size_t dropped)
{
  char prefix_text[MAX_LINE];
  char drop_text[64];
  size_t tail = MODEL_OUTPUT_SIZE;
  size_t start;
  size_t prefix_length;

  if (dropped > 0)
    snprintf (drop_text, sizeof (drop_text), "[... first %zu bytes dropped]\n", dropped);
  else
    drop_text[0] = 0;
  for (;;)
    {
      start = output_length > tail ? output_length - tail : 0;
      /* A byte-aligned tail cut can split one UTF-8 character in half, and
         the broken leading byte would then be quoted as \xNN noise even
         though the output itself is valid UTF-8: step to the next sequence
         start. */
      while (start < output_length && ((unsigned char)output[start] & 0xC0) == 0x80)
        start++;
      prefix_length = (size_t)snprintf (prefix_text, sizeof (prefix_text), "%s\n%s%s", prefix, drop_text,
                                        start != 0 ? "[output tail]\n" : "");
      if (prefix_length >= sizeof (prefix_text))
        return -1;
      if (toolcall_append_output (call, prefix_text, output + start, output_length - start) == 0)
        return 0;
      if (tail <= 256)
        return toolcall_append_result (call, "Command output could not be represented within the bounded context.");
      tail /= 2;
    }
}

/* The task_state tool only moves agent-held state, so it needs no
   command approval; the echo and transcript record keep the human
   watching. The result carries the committed list back to the model,
   so a delta update is confirmed without waiting for the next pinned
   request. */
static int
handle_task_state (ToolCall *call, const char *scope_root, char *steer)
{
  char error[MAX_LINE];
  char result[MAX_TASK_RENDER + MAX_LINE];
  const char *body;

  (void) scope_root;
  (void) steer;
  if (tasks_apply (call->task_args, error, sizeof (error)) < 0)
    {
      /* The error text names ids and rules, never model text, so it
         needs no display escape. */
      print_formatted ("Error: %s\n", error);
      if (toolcall_append_result (call, error) < 0)
        return -1;
      return 0;
    }
  if (!tasks_active ())
    return toolcall_append_result (call, "Task state cleared.") < 0 ? -1 : 0;
  body = tasks_render_body ();
  snprintf (result, sizeof (result), "Task state updated; the pinned list now reads:\n%s", body != NULL ? body : "");
  return toolcall_append_result (call, result) < 0 ? -1 : 0;
}

/* Echo the patch text so the human can review the exact hunks before
   deciding; print_formatted handles the pager-style flow control and
   print_data_line keeps control bytes from reprogramming the terminal. */
static void
print_patch_text (const char *patch)
{
  const char *line = patch;

  while (*line != 0)
    {
      const char *end = strchr (line, '\n');
      size_t length = end != NULL ? (size_t) (end - line) : strlen (line);

      print_data_line (line, length);
      if (end == NULL)
        break;
      line = end + 1;
    }
}

/* One handler per tool kind: each answers a single call and returns 0
   (the loop moves on to the next call) or -1 (the round aborts). `steer`
   points into the loop's MAX_COMMAND-byte steering buffer, so the
   decision prompts, the gated tools, and the post-execution steering
   all share one capacity by construction; the read-only tools mark it
   unused. The capture buffer below hoists the loop's old
   function-static under its own name: command, job, and task tails
   write here because 64 KiB does not fit on the stack, and nothing
   persists between calls beyond each user's own bounded copy. */
typedef int (*ToolHandler) (ToolCall *call, const char *scope_root, char *steer);

static char output[CAPTURE_SIZE + 1];

/* The read-only tools' bodies print like live command output — control
   bytes visible, nothing concealed — except under /quiet, where the bulk
   folds on screen the same way command output does: display-only, the
   model still receives the full body. An empty body prints nothing
   either way. */
static void
print_tool_body (const char *body, size_t length, const char *kind)
{
  if (print_quiet () && length > 0)
    print_folded_output (length, kind);
  else
    write_sanitized (body, length);
}

static int
handle_read_file (ToolCall *call, const char *scope_root, char *steer)
{
  ToolResult tool;
  (void) steer;

  if (call->path_count > 0)
    {
      unsigned char delivered[MAX_READ_PATHS];
      const char *list[MAX_READ_PATHS];
      char joined[MAX_LINE];
      size_t used = 0;
      size_t index;

      for (index = 0; index < (size_t)call->path_count; index++)
        list[index] = call->paths[index];
      /* One echo line names the whole survey; long lists truncate with
         the ellipsis, the same display mercy as any oversized label. */
      for (index = 0; index < (size_t)call->path_count; index++)
        {
          int written = snprintf (joined + used, sizeof (joined) - used, "%s%s", index ? ", " : "",
                                  list[index]);
          if (written < 0 || (size_t)written >= sizeof (joined) - used - 4)
            {
              snprintf (joined + used, sizeof (joined) - used, "%s…", index ? " " : "");
              break;
            }
          used += (size_t)written;
        }
      print_labeled_data ("\n[AI reads files]: ", joined);
      if (tool_read_files (scope_root, list, (size_t)call->path_count, &tool, delivered) < 0
          || tool.failed)
        {
          print_data_line (tool.status, strlen (tool.status));
          if (toolcall_append_result (call, tool.status) < 0)
            return -1;
          return 0;
        }
      /* The human watches the same numbered lines the model receives,
         written like live command output — control bytes visible as
         \xNN, so nothing is concealed and file bytes cannot reprogram
         the terminal. Each section header repeats the single-path
         status shape, so the panes route it exactly like one file's
         read. */
      print_tool_body (tool.body, tool.body_length, "file content");
      /* Only files that returned rows join the pinned ledger, and they
         join before the reply lands: a compaction triggered while
         appending the reply cannot then drop the fact that they were
         read. A section the shared budget exhausted delivers nothing,
         so it stays unpinned for a later single-path read. */
      for (index = 0; index < (size_t)call->path_count; index++)
        if (delivered[index])
          msg_note_read (call->paths[index], 1, 0, 0);
      if (append_bounded_output (call, tool.status, tool.body, tool.body_length, 0) < 0)
        return -1;
      return 0;
    }
  print_labeled_data ("\n[AI reads file]: ", call->path);
  if (tool_read_file (scope_root, call->path, call->offset, call->limit, &tool) < 0
      || tool.failed)
    {
      print_data_line (tool.status, strlen (tool.status));
      if (toolcall_append_result (call, tool.status) < 0)
        return -1;
      return 0;
    }
  /* The human watches the same numbered lines the model receives,
     written like live command output — control bytes visible as
     \xNN, so nothing is concealed and file bytes cannot reprogram
     the terminal. */
  print_tool_body (tool.body, tool.body_length, "file content");
  /* The read succeeded, so it joins the pinned ledger before the reply
     lands: a compaction triggered while appending the reply cannot then
     drop the fact that this file was read. */
  msg_note_read (call->path, call->offset, call->limit, 0);
  if (append_bounded_output (call, tool.status, tool.body, tool.body_length, 0) < 0)
    return -1;
  return 0;
}

static int
handle_list_dir (ToolCall *call, const char *scope_root, char *steer)
{
  ToolResult tool;
  (void) steer;

  print_labeled_data ("\n[AI lists dir]: ", call->path);
  if (tool_list_dir (scope_root, call->path, &tool) < 0 || tool.failed)
    {
      print_data_line (tool.status, strlen (tool.status));
      if (toolcall_append_result (call, tool.status) < 0)
        return -1;
      return 0;
    }
  print_tool_body (tool.body, tool.body_length, "directory listing");
  /* Listings join the ledger like reads: a compacted model re-lists
     directories it already listed just as readily as it re-reads files. */
  msg_note_read (call->path, call->offset, call->limit, 1);
  if (append_bounded_output (call, tool.status, tool.body, tool.body_length, 0) < 0)
    return -1;
  return 0;
}

static int
apply_patch_flow (ToolCall *call, const char *patch_text, const char *scope_root, char *steer)
{
  int execute = 0;
  char result[MAX_LINE];
  ToolResult tool;

  char offender[PATH_MAX];

  print_formatted ("\n[AI requests patch]\n");
  print_patch_text (patch_text);
  {
    char codex_offender[PATH_MAX];

    if (tool_patch_codex_markers (patch_text, codex_offender, sizeof (codex_offender)) == 1)
      {
        char safe[PATH_MAX];
        char message[PATH_MAX + 320];

        sanitize_data_text (safe, sizeof (safe), codex_offender, strlen (codex_offender));
        print_formatted ("Patch rejected: the Codex envelope (\"%s\") is not accepted here; "
                         "resend as SEARCH/REPLACE blocks: a path line relative to the "
                         "workspace root, '<<<<<<< SEARCH', the exact current lines, '=======', "
                         "the replacement lines, '>>>>>>> REPLACE'.\n",
                         safe);
        snprintf (message, sizeof (message),
                  "Error: the patch uses the Codex patch format (\"%s\"); this tool applies "
                  "SEARCH/REPLACE blocks only: a path line relative to the workspace root, "
                  "'<<<<<<< SEARCH', the exact current lines, '=======', the replacement lines, "
                  "'>>>>>>> REPLACE'. Resend the change in that form.",
                  safe);
        if (toolcall_append_result (call, message) < 0)
          return -1;
        return 0;
      }
  }
  if (tool_patch_confined (scope_root, patch_text, offender, sizeof (offender)) < 0)
    {
      char safe[PATH_MAX];
      char granted[1024];
      char message[PATH_MAX + 1280];

      sanitize_data_text (safe, sizeof (safe), offender, strlen (offender));
      roots_render_granted (granted, sizeof (granted), scope_root);
      print_formatted ("Patch blocked: %s resolves outside the workspace scope; %s.\n", safe, granted);
      snprintf (message, sizeof (message), "Error: %s resolves outside the workspace scope; %s.", safe, granted);
      if (toolcall_append_result (call, message) < 0)
        return -1;
      return 0;
    }
  if (steer[0] != 0)
    execute = 0;
  else if (full_access)
    execute = 1;
  else if (run_patch_decision (&execute, steer, MAX_COMMAND) < 0)
    return -1;
  if (execute)
    {
      if (tool_apply_patch (scope_root, patch_text, &tool) < 0 || tool.failed)
        {
          print_data_line (tool.status, strlen (tool.status));
          if (toolcall_append_result (call, tool.status) < 0)
            return -1;
          if (run_post_execution_steer (steer, MAX_COMMAND) < 0)
            return -1;
          return 0;
        }
      patches_applied++;
      print_data_line (tool.status, strlen (tool.status));
      if (toolcall_append_result (call, tool.status) < 0)
        return -1;
      if (run_post_execution_steer (steer, MAX_COMMAND) < 0)
        return -1;
    }
  else
    {
      snprintf (result, sizeof (result), "%s",
                steer[0] != 0 ? "Patch skipped because the human supplied a new direction."
                              : "Patch refused by the human.");
      if (toolcall_append_result (call, result) < 0)
        return -1;
    }
  return 0;
}

static int
handle_search_replace (ToolCall *call, const char *scope_root, char *steer)
{
  return apply_patch_flow (call, call->patch, scope_root, steer);
}

/* write_file rides the same engine as search_replace: the body becomes
   a create-form envelope, so the approval boundary, the writable-root
   confinement, the rename-atomic save, the worklog, and the undo
   journal all stay the patch code's instead of a second write path. */
static int
handle_write_file (ToolCall *call, const char *scope_root, char *steer)
{
  static char envelope[MAX_PATCH + 2 * PATH_MAX + 96];
  int built;
  char message[640];

  print_labeled_data ("\n[AI writes file]: ", call->path);
  built = tool_write_envelope (envelope, sizeof (envelope), call->path, call->patch);
  if (built != 0)
    {
      if (built < 0)
        snprintf (message, sizeof (message),
                  "Error: write_file content is too large for one call; build the file with "
                  "search_replace hunks instead.");
      else
        snprintf (message, sizeof (message),
                  "Error: write_file content contains a whole line that is a patch marker "
                  "(<<<<<<< SEARCH, =======, or >>>>>>> REPLACE); send the body without that "
                  "exact line, or write the file through the terminal tool.");
      print_data_line (message, strlen (message));
      if (toolcall_append_result (call, message) < 0)
        return -1;
      return 0;
    }
  return apply_patch_flow (call, envelope, scope_root, steer);
}

/* The read-only search pair mirrors handle_list_dir: no approval, the
   result rides the bounded-output path, and the ledger learns the sweep
   through the command side door so a compacted model narrows instead of
   repeating it. */
static int
handle_grep (ToolCall *call, const char *scope_root, char *steer)
{
  ToolResult tool;
  char what[PATH_MAX + 288];
  (void) steer;

  snprintf (what, sizeof (what), "%.200s in %.380s", call->pattern, call->path);
  if (search_engine_external ())
    print_labeled_data ("\n[AI greps (rg)]: ", what);
  else
    print_labeled_data ("\n[AI greps]: ", what);
  if (tool_grep (scope_root, call->path, call->pattern, call->glob, call->case_fold, call->context, &tool)
        < 0
      || tool.failed)
    {
      print_data_line (tool.status, strlen (tool.status));
      if (toolcall_append_result (call, tool.status) < 0)
        return -1;
      return 0;
    }
  print_tool_body (tool.body, tool.body_length, "grep matches");
  msg_note_cmd_read (call->path, call->pattern);
  if (append_bounded_output (call, tool.status, tool.body, tool.body_length, 0) < 0)
    return -1;
  return 0;
}

static int
handle_find_files (ToolCall *call, const char *scope_root, char *steer)
{
  ToolResult tool;
  char what[PATH_MAX + 288];
  (void) steer;

  snprintf (what, sizeof (what), "%.120s in %.380s", call->glob, call->path);
  if (search_engine_external ())
    print_labeled_data ("\n[AI finds files (fd)]: ", what);
  else
    print_labeled_data ("\n[AI finds files]: ", what);
  if (tool_find_files (scope_root, call->path, call->glob, call->find_type, &tool) < 0 || tool.failed)
    {
      print_data_line (tool.status, strlen (tool.status));
      if (toolcall_append_result (call, tool.status) < 0)
        return -1;
      return 0;
    }
  print_tool_body (tool.body, tool.body_length, "find results");
  msg_note_cmd_read (call->path, call->glob);
  if (append_bounded_output (call, tool.status, tool.body, tool.body_length, 0) < 0)
    return -1;
  return 0;
}

/* The tool result a scope-blocked command reports: the granted roots
   ride along, the same clause every other scope refusal carries,
   because that clause is the only guidance which survives context
   compaction. Returns 0, or -1 when the result cannot be appended. */
static int
append_scope_blocked_result (ToolCall *call, const char *scope_root)
{
  char granted[1024];
  char message[1216];

  roots_render_granted (granted, sizeof (granted), scope_root);
  snprintf (message, sizeof (message),
            "Error: command references a path outside the workspace scope; %s.", granted);
  return toolcall_append_result (call, message) < 0 ? -1 : 0;
}

/* The commit-convention gate's reporter: 0 when `call->command` is
   clean, 1 when a violation is appended as a tool result naming the
   convention and exactly what to strip, so the model rewrites the
   message and re-lands in one round, -1 when the result cannot be
   appended. The gate is default-on and sits beside the --no-vcs
   guard: full access does not waive it, and --no-vcs stays a
   superset. */
static int
append_commit_convention_blocked_result (ToolCall *call)
{
  int violation = run_commit_convention_violation (call->command);
  const char *why;

  if (violation == RUN_COMMIT_CONVENTION_OK)
    return 0;
  if (violation == RUN_COMMIT_CONVENTION_MERGE)
    why = "Error: git merge is refused by the commit-convention gate; "
          "land branches by rebasing, or leave the merge to the operator.";
  else
    why = "Error: attribution footers are refused by the commit-convention gate; "
          "strip Co-Authored-By:, \"Generated with\", and the robot emoji line "
          "from the commit message, then re-land.";
  if (toolcall_append_result (call, why) < 0)
    return -1;
  return 1;
}

static int
handle_start_job (ToolCall *call, const char *scope_root, char *steer)
{
  int convention;
  int execute = 0;
  char result[MAX_LINE];

  int job_id = 0;

  print_labeled_data ("\n[AI starts job]: ", call->command);
  if (cli_no_shell ())
    {
      if (toolcall_append_result (call, "Error: background jobs are disabled by --no-shell.") < 0)
        return -1;
      return 0;
    }
  /* Same rule as the terminal tool: a backgrounded commit is still a
     commit, and full access does not waive the human's history. */
  if (cli_no_vcs () && run_git_history_command (call->command))
    {
      if (toolcall_append_result (call,
                              "Error: git commit, git tag, and git push are disabled by --no-vcs; "
                              "leave history to the operator.")
          < 0)
        return -1;
      return 0;
    }
  convention = append_commit_convention_blocked_result (call);
  if (convention > 0)
    return 0;
  if (convention < 0)
    return -1;
  if (run_validate_workspace_command (call->command) < 0)
    return append_scope_blocked_result (call, scope_root);
  /* The same staged summary for a commit a job start would run: the
     job prompts for approval exactly like a terminal command, so it
     gets the same what-would-this-land row above its prompt. */
  if (steer[0] == 0 && !full_access && trusted_prefix_matches (call->command) == NULL
      && run_git_history_command (call->command))
    {
      char staged[MAX_LINE];

      run_commit_stat_line (staged, sizeof (staged));
      if (staged[0] != 0)
        print_labeled_data ("[staged]: ", staged);
    }
  if (steer[0] != 0)
    execute = 0;
  else if (full_access)
    execute = 1;
  else if (run_command_decision (call, &execute, steer, MAX_COMMAND) < 0)
    return -1;
  if (execute)
    {
      int spawned = job_spawn (call->command, &job_id, scope_root,
                               cli_workspace_directory () != NULL && !full_access && !run_shell_direct ()
                                   && landlock_enabled,
                               session_name ());

      if (spawned < 0)
        {
          snprintf (result, sizeof (result), "%s", spawned == -2
                      ? "Error: too many jobs are running; stop one with job stop before starting another."
                      : "Execution error: cannot start the job.");
          if (toolcall_append_result (call, result) < 0)
            return -1;
          return 0;
        }
      print_formatted ("[job %d started] log: %s\n", job_id, job_by_id (job_id)->log_path);
      print_jobs_status ();
      /* A job counts at spawn: it passed the approval boundary, and
         its exit status arrives asynchronously in the job log. */
      run_landing_note (call->command);
      snprintf (result, sizeof (result),
                "[job %d started] Output appends to the job log; it is exempt from the command timeout. "
                "Poll with job status %d and stop it with job stop %d when done.",
                job_id, job_id, job_id);
      if (toolcall_append_result (call, result) < 0)
        return -1;
      if (run_post_execution_steer (steer, MAX_COMMAND) < 0)
        return -1;
    }
  else
    {
      snprintf (result, sizeof (result), "%s",
                steer[0] != 0 ? "Job skipped because the human supplied a new direction."
                              : "Job refused by the human.");
      if (toolcall_append_result (call, result) < 0)
        return -1;
    }
  return 0;
}

static int
handle_job_status (ToolCall *call, const char *scope_root, char *steer)
{
  char result[MAX_LINE];
  size_t output_length = 0;
  size_t dropped_length = 0;
  (void) scope_root;
  (void) steer;

  reap_jobs ();
  if (call->job_id == 0)
    {
      char listing[MAX_JOBS * 720 + 64];

      if (jobs_list (listing, sizeof (listing)) == 0)
        {
          print_formatted ("[job status] no jobs\n");
          if (toolcall_append_result (call, "No jobs have been started.") < 0)
            return -1;
          return 0;
        }
      if (toolcall_append_result (call, listing) < 0)
        return -1;
      return 0;
    }
  {
    Job *job = job_by_id (call->job_id);

    if (job == NULL)
      {
        snprintf (result, sizeof (result), "Error: no job with id %d; use job list to see them.",
                  call->job_id);
        print_formatted ("%s\n", result);
        if (toolcall_append_result (call, result) < 0)
          return -1;
        return 0;
      }
    {
      long elapsed = (long)(time (NULL) - job->started);
      const char *state = job_state_name (job);
      char label[48];

      snprintf (label, sizeof (label), "[job %d] %s: ", job->id, state);
      print_labeled_data (label, job->command);
      if (job->state == JOB_RUNNING)
        snprintf (result, sizeof (result), "job %d: running, %lds elapsed. Log tail:", job->id, elapsed);
      else if (job->state == JOB_PAUSED)
        snprintf (result, sizeof (result),
                  "job %d: paused by a job-control signal, %lds elapsed, pid %d. "
                  "Resume with kill -CONT %d, or job stop %d ends it. Log tail:",
                  job->id, elapsed, job->pid, job->pid, job->id);
      else
        snprintf (result, sizeof (result), "job %d: %s after %lds, exit status %d. Log tail:", job->id, state,
                  (long)(job->finished - job->started), job->exit_status);
      output_length = read_log_tail (job->log_path, output, CAPTURE_SIZE, &dropped_length);
      /* The human watches the same log tail the model receives,
         written like live command output, control bytes visible,
         so nothing is concealed. write_sanitized tracks the
         partial line or later notices would glue to it. Under /quiet
         the tail stays off screen: outcome and totals stay, the
         bulk does not. */
      if (print_quiet ())
        {
          char state[64];

          if (job->state == JOB_RUNNING)
            snprintf (state, sizeof (state), "still running");
          else if (job->state == JOB_PAUSED)
            snprintf (state, sizeof (state), "paused");
          else
            snprintf (state, sizeof (state), "exit status %d", job->exit_status);
          print_folded_output (dropped_length + output_length, state);
        }
      else
        write_sanitized (output, output_length);
      print_line_break ();
      if (append_bounded_output (call, result, output, output_length, dropped_length) < 0)
        return -1;
    }
  }
  return 0;
}

static int
handle_stop_job (ToolCall *call, const char *scope_root, char *steer)
{
  int execute = 0;
  char result[MAX_LINE];
  size_t output_length = 0;
  size_t dropped_length = 0;
  (void) scope_root;

  Job *job;

  print_formatted ("\n[AI stops job]: %d\n", call->job_id);
  if (cli_no_shell ())
    {
      if (toolcall_append_result (call, "Error: background jobs are disabled by --no-shell.") < 0)
        return -1;
      return 0;
    }
  if (steer[0] != 0)
    execute = 0;
  else if (full_access)
    execute = 1;
  else if (run_stop_decision (&execute, steer, MAX_COMMAND) < 0)
    return -1;
  if (!execute)
    {
      snprintf (result, sizeof (result), "%s",
                steer[0] != 0 ? "Stop skipped because the human supplied a new direction."
                              : "Stop refused by the human.");
      if (toolcall_append_result (call, result) < 0)
        return -1;
      return 0;
    }
  reap_jobs ();
  job = job_by_id (call->job_id);
  if (job == NULL)
    {
      snprintf (result, sizeof (result), "Error: no job with id %d; use job list to see them.",
                call->job_id);
      print_formatted ("%s\n", result);
      if (toolcall_append_result (call, result) < 0)
        return -1;
      return 0;
    }
  if (job->state == JOB_RUNNING || job->state == JOB_PAUSED)
    {
      job_terminate (job);
      print_formatted ("[job %d stopped] status %d\n", job->id, job->exit_status);
      print_jobs_status ();
      snprintf (result, sizeof (result), "[job %d stopped] exit status %d. Log tail:", job->id,
                job->exit_status);
    }
  else
    snprintf (result, sizeof (result), "[job %d already %s] exit status %d. Log tail:", job->id,
              job_state_name (job), job->exit_status);
  output_length = read_log_tail (job->log_path, output, CAPTURE_SIZE, &dropped_length);
  if (print_quiet ())
    {
      char state[64];

      snprintf (state, sizeof (state), "exit status %d", job->exit_status);
      print_folded_output (dropped_length + output_length, state);
    }
  else
    write_sanitized (output, output_length);
  print_line_break ();
  if (append_bounded_output (call, result, output, output_length, dropped_length) < 0)
    return -1;
  if (run_post_execution_steer (steer, MAX_COMMAND) < 0)
    return -1;
  return 0;
}

/* One job tool, four actions. The parser has already vetted the
   argument shape, so this only routes: start spawns the command under
   the same approval rules as a foreground run, status and list are
   read-only peeks (list is status over every job), and stop walks the
   termination ladder behind its own approval. */
static int
handle_job (ToolCall *call, const char *scope_root, char *steer)
{
  switch (call->job_action)
    {
    case JOB_ACTION_START:
      return handle_start_job (call, scope_root, steer);
    case JOB_ACTION_STATUS:
      return handle_job_status (call, scope_root, steer);
    case JOB_ACTION_LIST:
      /* list is status with no id; drop any id the call carried. */
      call->job_id = 0;
      return handle_job_status (call, scope_root, steer);
    case JOB_ACTION_STOP:
      return handle_stop_job (call, scope_root, steer);
    default:
      break;
    }
  print_formatted ("Error: job call without an action; use start, status, stop, or list.\n");
  return toolcall_append_result (call, "Error: job call without an action; use start, status, stop, or list.");
}

/* Collect the fanned-out subagents: every settled slot hands its result
   to the call that spawned it, in spawn order, so the conversation reads
   the results in the order the model asked for them. One drain offers
   the human the post-execution steering a sequential delegation offered
   after each run. */
static int
drain_task_slots (char *steer)
{
  int drained = 0;

  while (run_task_pending () > 0)
    {
      ToolCall *call = NULL;
      const char *transcript = NULL;
      size_t output_length = 0;
      size_t dropped_length = 0;
      int status = 0;
      int timed_out = 0;
      char result[MAX_LINE];
      /* Just "\nTranscript: " plus one MAX_PATH path, so the combined
         result provably fits MAX_LINE. */
      char transcript_note[MAX_PATH + 16];

      if (run_task_wait (&call, output, CAPTURE_SIZE, &output_length, &dropped_length, &status,
                         &timed_out, &transcript)
          != 1)
        break;
      /* A reserved transcript is the pointer that keeps the delegation's
         full run findable after this bounded output tail. */
      transcript_note[0] = 0;
      if (transcript != NULL)
        snprintf (transcript_note, sizeof (transcript_note), "\nTranscript: %s", transcript);
      if (timed_out)
        snprintf (result, sizeof (result), "Subagent timed out after %d seconds.%s\nOutput tail:",
                  command_timeout, transcript_note);
      else
        snprintf (result, sizeof (result), "Subagent finished, exit status %d.%s\nOutput tail:",
                  status, transcript_note);
      if (append_bounded_output (call, result, output, output_length, dropped_length) < 0)
        return -1;
      drained++;
    }
  if (drained > 0 && run_post_execution_steer (steer, MAX_COMMAND) < 0)
    return -1;
  return 0;
}

static int
handle_task (ToolCall *call, const char *scope_root, char *steer)
{
  int execute = 0;
  (void) scope_root;

  print_formatted ("\n[AI delegates task]:\n");
  print_data_line (call->command, strlen (call->command));
  if (subagent_depth)
    {
      if (toolcall_append_result (call,
                              "Error: delegation is disabled inside subagents; handle the subtask yourself.")
          < 0)
        return -1;
      return 0;
    }
  /* Terminal mode needs no gate here: the child's own command
     approvals reach the human through /dev/tty. Under the TUI they
     cannot, so an `a` runs the child --no-shell and only `f` (or
     prior full access) grants it commands without approval. */
  if (steer[0] != 0)
    execute = 0;
  else if (full_access)
    execute = 1;
  else if (run_command_decision (call, &execute, steer, MAX_COMMAND) < 0)
    return -1;
  if (execute && run_task_slots_free () == 0)
    {
      /* The table is bounded but a delegation is never refused: a full
         table drains here and this call takes the freed slot, so a big
         fan-out runs in batches instead of failing. */
      if (drain_task_slots (steer) < 0)
        return -1;
      if (steer[0] != 0)
        execute = 0;
    }
  if (execute)
    {
      if (run_task_spawn (call, call->command) < 0)
        {
          if (toolcall_append_result (call,
                                  "Error: cannot start the subagent; fork or /proc/self/exe failed.")
              < 0)
            return -1;
          return 0;
        }
      /* The result joins the conversation when the table drains at the
         end of this tool round. */
    }
  else
    {
      char result[MAX_LINE];

      snprintf (result, sizeof (result), "%s",
                steer[0] != 0 ? "Task skipped because the human supplied a new direction."
                              : "Task refused by the human.");
      if (toolcall_append_result (call, result) < 0)
        return -1;
    }
  return 0;
}

/* Read-shaped terminal commands join the ledger through the side door
   the model actually uses: exploration runs through rg/grep/sed/cat at
   least as readily as through read_file, and a compaction used to cost
   those reads just the same. Each &&/;/|-chained segment whose first
   word is a reader notes the workspace files it names - flags, patterns,
   and programs fall to the stat() check - recording the path and the
   segment, never the output. */
static void
note_command_reads (const char *command, const char *scope_root)
{
  static const char *const readers[] = { "sed", "grep", "cat", "head", "tail", "awk", "rg", NULL };
  /* Command text can reach MAX_COMMAND; the scanner only needs enough
     to find the reader word and its paths, and the ledger truncates the
     segment anyway, so a bounded copy keeps the frame small. */
  char text[1024];
  char *segment;
  char *segments;

  snprintf (text, sizeof (text), "%.1000s", command);
  for (segment = strtok_r (text, "&;|", &segments); segment != NULL;
       segment = strtok_r (NULL, "&;|", &segments))
    {
      char label[256];
      char *word;
      char *words;
      const char *base;
      size_t index;

      while (*segment == ' ' || *segment == '\t')
        segment++;
      /* The scan below splits the segment in place, so the pristine
         text is copied first; it is what the ledger entry shows. */
      snprintf (label, sizeof (label), "%.200s", segment);
      word = strtok_r (segment, " \t", &words);
      if (word == NULL)
        continue;
      base = strrchr (word, '/');
      base = base != NULL ? base + 1 : word;
      for (index = 0; readers[index] != NULL && strcmp (base, readers[index]) != 0; index++)
        ;
      if (readers[index] == NULL)
        continue;
      while ((word = strtok_r (NULL, " \t", &words)) != NULL)
        {
          size_t length = strlen (word);
          const char *relative;
          char full[PATH_MAX];
          struct stat info;

          if (word[0] == '-' || length >= MAX_PATH)
            continue;
          /* A sed range often arrives quoted; one surrounding pair is
             stripped so a quoted path still resolves. */
          if (length >= 2 && (word[0] == '\'' || word[0] == '"') && word[length - 1] == word[0])
            {
              word[length - 1] = 0;
              word++;
              length -= 2;
            }
          if (length == 0)
            continue;
          relative = word;
          if (word[0] == '/')
            {
              size_t root_length = strlen (scope_root);

              if (strncmp (word, scope_root, root_length) != 0 || word[root_length] != '/')
                continue;
              relative = word + root_length + 1;
              snprintf (full, sizeof (full), "%s", word);
            }
          else
            {
              while (relative[0] == '.' && relative[1] == '/')
                relative += 2;
              if (relative[0] == 0)
                continue;
              snprintf (full, sizeof (full), "%s/%s", scope_root, relative);
            }
          if (stat (full, &info) == 0 && S_ISREG (info.st_mode))
            msg_note_cmd_read (relative, label);
        }
    }
}

static int
handle_terminal (ToolCall *call, const char *scope_root, char *steer)
{
  int convention;
  int execute = 0;
  int status;
  int timed_out = 0;
  size_t output_length = 0;
  size_t dropped_length = 0;
  char result[MAX_LINE];

  print_labeled_data ("\n[AI requests command]: ", call->command);
  if (cli_no_shell ())
    {
      if (toolcall_append_result (call,
                              "Error: the terminal tool is disabled by --no-shell; use read_file, list_dir, "
                              "grep, find_files, search_replace, write_file, or task_state.")
          < 0)
        return -1;
      return 0;
    }
  /* Ahead of the approval branch on purpose: force mode answers "the
     machine may act", while this guard encodes "the human still owns
     history" — full access must not slip a commit through. The
     convention gate travels with it: default-on, unwavable. */
  if (cli_no_vcs () && run_git_history_command (call->command))
    {
      if (toolcall_append_result (call,
                              "Error: git commit, git tag, and git push are disabled by --no-vcs; "
                              "leave history to the operator.")
          < 0)
        return -1;
      return 0;
    }
  convention = append_commit_convention_blocked_result (call);
  if (convention > 0)
    return 0;
  if (convention < 0)
    return -1;
  if (run_validate_workspace_command (call->command) < 0)
    return append_scope_blocked_result (call, scope_root);
  /* The approval line shows what the commit would land: one staged
     summary row above the prompt, computed read-only before the human
     decides. Only the prompting path pays for it — full access, forced
     steering, a pre-supplied steer answer, and a trusted first word
     skip prompt and stat alike — and a missing stat never blocks or
     delays the approval. */
  if (steer[0] == 0 && !full_access && trusted_prefix_matches (call->command) == NULL
      && run_git_history_command (call->command))
    {
      char staged[MAX_LINE];

      run_commit_stat_line (staged, sizeof (staged));
      if (staged[0] != 0)
        print_labeled_data ("[staged]: ", staged);
    }
  if (steer[0] != 0)
    execute = 0;
  else if (full_access)
    execute = 1;
  else if (run_command_decision (call, &execute, steer, MAX_COMMAND) < 0)
    return -1;
  if (execute)
    {
      if (run_command (call->command, output, CAPTURE_SIZE, &output_length, &dropped_length, &status,
                       &timed_out)
          < 0)
        {
          snprintf (result, sizeof (result), "Execution error: %s", strerror (errno));
          if (toolcall_append_result (call, result) < 0)
            return -1;
          return 0;
        }
      if (timed_out)
        snprintf (result, sizeof (result), "[command timed out after %d seconds] exit status %d. Output:",
                  command_timeout, status);
      else
        {
          snprintf (result, sizeof (result), "[command completed] exit status %d. Output:", status);
          /* Reads through the command join the ledger before the reply
             lands, exactly like the file tools: a compaction triggered
             by the reply cannot drop the fact of the read. */
          note_command_reads (call->command, scope_root);
          /* A history verb joins the landing tally only when the
             command itself succeeded; failures and refusals never
             count. */
          if (status == 0)
            run_landing_note (call->command);
        }
      if (append_bounded_output (call, result, output, output_length, dropped_length) < 0)
        return -1;
      if (run_post_execution_steer (steer, MAX_COMMAND) < 0)
        return -1;
    }
  else
    {
      snprintf (result, sizeof (result), "%s",
                steer[0] != 0 ? "Execution skipped because the human supplied a new direction."
                              : "Execution refused by the human.");
      if (toolcall_append_result (call, result) < 0)
        return -1;
    }
  return 0;
}

/* A plugin tool call runs the plugin's Lisp function over the raw
   argument JSON and returns the handler's value as the tool result: a
   tool call is model-initiated, so its result is its only channel and
   nothing is steered here. The hosts the handler calls gate themselves
   exactly as in a /command handler, and a failure rides back to the
   model as the tool result so the round continues. */
static int
handle_lisp_tool (ToolCall *call, const char *scope_root, char *steer)
{
  char result[MAX_COMMAND];

  (void) scope_root;
  (void) steer;
  /* The label line every other tool prints: without it a plugin handler
     runs invisibly, and an approval prompt it raises through ai-run
     would appear with no tool context around it. */
  print_labeled_data ("\n[AI runs lisp tool]: ", call->name);
  lisp_run_tool (call->name, call->tool_args, result, sizeof (result));
  if (toolcall_append_result (call, result) < 0)
    return -1;
  return 0;
}

/* A memory call applies its raw arguments directly: the module validates
   the schema and enforces the caps, its note becomes the tool result, and
   the marker echoes to the thoughts pane. Nothing is steered because a
   durable fact is workspace state, not a host side effect. */
static int
handle_memory (ToolCall *call, const char *scope_root, char *steer)
{
  char result[MAX_COMMAND];

  (void) scope_root;
  (void) steer;
  print_labeled_data ("\n[AI memory tool]: ", call->name);
  memory_apply (call->task_args, result, sizeof (result));
  print_formatted ("[memory] %s\n", result);
  if (toolcall_append_result (call, result) < 0)
    return -1;
  return 0;
}

/* The sanctioned mid-run question channel. The question prints with the
   label every tool gets, and the answer arrives through the interactive
   reader the approval prompts share — a terminal, the TUI's stdin pipe,
   or /dev/tty behind a supervised one-shot — then rides back as the
   tool result so the round continues with the missing information. The
   read blocks without a timeout by design: the human is the brake, and
   a run that wants no questions starts --no-ask. Nobody reachable fails
   soft — a question no one can answer must not kill the run the way a
   refused approval aborts it — and a subagent or an ask-disabled run
   gets a refusal, since neither has a human on this channel. */
static int
handle_ask_user (ToolCall *call, const char *scope_root, char *steer)
{
  char answer[MAX_COMMAND];

  (void) scope_root;
  (void) steer;
  print_labeled_data ("\n[AI asks]: ", call->question);
  if (subagent_depth || !ask_user_enabled || cli_no_ask ())
    {
      if (toolcall_append_result (call,
                                  "Error: no human is reachable on this channel (ask_user is "
                                  "disabled for this run, or this is a subagent). Proceed with "
                                  "your best judgment and report what you could not determine "
                                  "in your final answer.") < 0)
        return -1;
      return 0;
    }
  if (steering_read_interactive_line ("[answer]: ", answer, sizeof (answer)) < 0)
    {
      if (toolcall_append_result (call,
                                  "Error: no human is reachable: no terminal is attached to "
                                  "this run. Proceed with your best judgment and report what "
                                  "you could not determine.") < 0)
        return -1;
      return 0;
    }
  if (answer[0] == 0)
    strcpy (answer, "(The human submitted an empty answer and provided no information.)");
  print_formatted ("[ask] %s\n", answer);
  if (toolcall_append_result (call, answer) < 0)
    return -1;
  return 0;
}

static const struct
{
  ToolKind kind;
  ToolHandler handler;
} tool_handlers[] =
{
  {TOOL_TERMINAL, handle_terminal},
  {TOOL_TASK_STATE, handle_task_state},
  {TOOL_READ_FILE, handle_read_file},
  {TOOL_LIST_DIR, handle_list_dir},
  {TOOL_GREP, handle_grep},
  {TOOL_FIND_FILES, handle_find_files},
  {TOOL_SEARCH_REPLACE, handle_search_replace},
  {TOOL_WRITE_FILE, handle_write_file},
  {TOOL_JOB, handle_job},
  {TOOL_TASK, handle_task},
  {TOOL_LISP, handle_lisp_tool},
  {TOOL_MEMORY, handle_memory},
  {TOOL_ASK_USER, handle_ask_user},
};

/* The wrap-up window refuses its gated tools at the door. The closing
   window (the ladder's tail entry) ends the turn in text: a tool that
   changes the workspace or spawns work would land after the model's
   last chance to read the result, so only read-only tools and ask_user
   go through their handlers. The rescue window (the early entry, a
   quarter of the budget with zero edits) inverts the pressure: the
   model has collected enough context, so the exploration tools are
   the refused ones until its first edit lands — read_file, the edit
   tools, and the shell stay live. A job's start action and a task
   spawn background work either way, so both flavors refuse them. */
static int
wrapup_refuse_call (ToolCall *call)
{
  int rescue = wrapup_mode == 1;
  char message[MAX_NAME + 320];

  switch (call->kind)
    {
    case TOOL_JOB:
      /* Only start spawns work; status, list, and stop read or end
         jobs, so they pass in both windows. */
      if (call->job_action != JOB_ACTION_START)
        return 0;
      break;
    case TOOL_TASK:
      break;
    case TOOL_TERMINAL:
    case TOOL_SEARCH_REPLACE:
    case TOOL_WRITE_FILE:
      if (rescue)
        return 0;
      break;
    case TOOL_GREP:
    case TOOL_FIND_FILES:
    case TOOL_LIST_DIR:
      if (!rescue)
        return 0;
      break;
    default:
      return 0;
    }
  snprintf (message, sizeof (message),
            rescue
              ? "Error: the wrap-up window is active: %s is refused until your first edit "
                "lands — you have read enough. Land your edits; read_file, edits, and shell "
                "commands still answer."
              : "Error: the wrap-up window is active: %s is refused for the rest of this turn. "
                "Finish your answer in text; read-only tools still answer.",
            call->name);
  print_formatted ("[wrap-up window] %s refused\n", call->name);
  if (toolcall_append_result (call, message) < 0)
    return -1;
  return 1;
}

int
dispatch_tool_calls (ToolCall *calls, size_t call_count,
                     const char *workspace_root, const char *current_directory)
{
  char steer[MAX_COMMAND];
  const char *scope_root = cli_workspace_directory () != NULL ? workspace_root : current_directory;
  size_t index;

  steer[0] = 0;
  reap_jobs ();
  for (index = 0; index < call_count; index++)
    {
      ToolCall *call = &calls[index];
      ToolHandler handler = NULL;
      size_t entry;

      if (call->valid && call->supported)
        for (entry = 0; entry < nelem (tool_handlers); entry++)
          if (tool_handlers[entry].kind == call->kind)
            {
              handler = tool_handlers[entry].handler;
              break;
            }
      if (handler != NULL)
        {
          int refused;

          if (wrapup_mode)
            {
              refused = wrapup_refuse_call (call);
              if (refused < 0)
                {
                  run_task_cancel ();
                  return -1;
                }
              if (refused > 0)
                continue;
            }
          if (handler (call, scope_root, steer) < 0)
            {
              /* Quit or fatal error: no spawned subagent may outlive
                 the round that died here. */
              run_task_cancel ();
              return -1;
            }
          continue;
        }
      if (call->overflow)
        {
          char message[MAX_NAME + 320];

          /* The transport could not deliver this call's arguments whole:
             report the tool, the bound, and the recovery, then keep going
             so the sibling calls and the next round still happen. */
          snprintf (message, sizeof (message),
                    "Error: the %s call exceeded the %d byte streamed-argument limit and its arguments "
                    "were discarded, so nothing ran. Land the change as smaller patches, one file per "
                    "search_replace call, and read only the range you need.",
                    call->name, (int) MAX_STREAM_ARGUMENTS);
          print_formatted ("%s\n", message);
          if (toolcall_append_result (call, message) < 0)
            return -1;
          continue;
        }
      if (!call->valid)
        {
          print_formatted ("Error: malformed or missing tool arguments.\n");
          if (toolcall_append_result (call, "Error: malformed or missing tool arguments.") < 0)
            return -1;
        }
      else
        {
          if (toolcall_append_result (call,
                                      "Error: unsupported tool; use run_terminal_command, read_file, list_dir, "
                                      "grep, find_files, search_replace, write_file, task_state, task, "
                                      "job, ask_user, or a plugin tool.")
              < 0)
            return -1;
        }
    }
  /* Fan-out settles before the next AI request: every spawned subagent
     hands its result to the call that made it, so no child outlives the
     round. */
  if (run_task_pending () > 0 && drain_task_slots (steer) < 0)
    return -1;
  /* The registered drain joins the queued lines and runs any /btw
     command lines here, between the tool output and the next request. */
  if (steering_drain (steer, sizeof (steer)) < 0)
    return -1;
  if (steer[0] != 0)
    {
      char user_message[MAX_COMMAND + 64];

      snprintf (user_message, sizeof (user_message), "HUMAN STEERING DURING TOOL EXECUTION: %s", steer);
      if (msg_add_text ("user", user_message, 0) < 0)
        return -1;
    }
  return 0;
}
