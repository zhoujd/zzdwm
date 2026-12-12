/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_JOBS_H
#define AI_JOBS_H

#include <limits.h>
#include <stddef.h>
#include <sys/types.h>
#include <time.h>

#include "def.h"

/* The Makefile hands every header to the compiler on its own, where musl
   hides PATH_MAX from a bare -std=c11 unit; glibc always defines it. */
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define MAX_JOBS 16

/* Background jobs: run_command children without the foreground wait.
   Exited entries stay pollable until the table fills, then the oldest
   finished one is evicted for a new job. */
typedef enum
{
  JOB_RUNNING,
  /* Stopped by job control (SIGTTIN/SIGTSTP/SIGSTOP) and still live:
     resumable by SIGCONT — job_status names the pid so the model can
     run kill -CONT itself — and terminable by job_terminate. */
  JOB_PAUSED,
  JOB_EXITED,
  /* Terminal: job_terminate already escalated this one. */
  JOB_STOPPED
} JobState;

typedef struct
{
  int used;
  int id;
  pid_t pid;
  char command[MAX_COMMAND];
  char log_path[PATH_MAX + 32];
  time_t started;
  time_t finished;
  JobState state;
  int exit_status;
} Job;

/* Look up a job by its id. Returns the table entry, or NULL when no job
   with that id exists; the entry stays valid until the next call into
   this module, which may reuse its slot. */
Job *job_by_id (int id);

/* The state name exactly as the job_status and stop_job messages print
   it: "running", "paused", "exited", or "stopped". */
const char *job_state_name (const Job *job);

/* The job_status listing for a call without an id: one line per job for
   the human through the labeled-data printers, and the same facts folded
   into `listing` for the model. Each running job also carries the last
   few lines of its job log, on screen and in `listing` alike, so a poll
   without an id still shows progress (job_status with the id remains
   the exact, fuller tail). `listing` gets the summary text,
   NUL-terminated within `capacity` (which must exceed 0 and is expected
   to size MAX_JOBS entries with their tail blocks). Returns the number
   of listed jobs; 0 means the table is empty and nothing was written
   but the terminator. */
int jobs_list (char *listing, size_t capacity);

/* Print the [jobs] status line so the TUI status line and the plain
   terminal both see the live-job picture whenever it changes. */
void print_jobs_status (void);

/* Harvest finished job children without blocking; statuses are fresh
   whenever the model can ask, which is whenever a round begins.
   Job-control stops and resumes are tracked too: SIGTTIN/SIGTSTP moves
   a job to JOB_PAUSED and SIGCONT back to JOB_RUNNING, so a stopped
   job is never invisible. */
void reap_jobs (void);

/* Terminate one job: SIGCONT first so a job-control-stopped child runs
   the SIGTERM instead of holding it pending, then SIGTERM to the process
   group, a grace second, and SIGKILL. Updates the entry's state, exit
   status, and finish time. */
void job_terminate (Job *job);

/* Jobs never outlive the agent silently: normal exit paths register this
   via atexit, it terminates every live job, and says how many. */
void jobs_shutdown (void);

/* --clean: unlink every job log past runs left in either location —
   ~/.ai/jobs and /tmp/ai-jobs-<user> — print the count, and return it.
   Only *.log files go, so anything else kept there survives; the
   directories stay, since the next job recreates them as needed. */
int jobs_clean_logs (void);

/* Fork a run_command-style child with three changes: stdin comes from
   /dev/null, stdout and stderr append to a job log —
   ~/.ai/jobs/<session>-<pid>.log when session names one, otherwise
   /tmp/ai-jobs-<user>/<pid>.log, the pid being the child's — and the
   child gets its own session so it never touches the agent's controlling
   terminal; nobody waits. The caller owns the workspace-scope decision:
   confine_root is the workspace root when scoped and the current
   directory otherwise, and confine is nonzero only when the child must
   be landlock-confined to confine_root before exec — a scoped workspace
   stays the boundary even though the human approved the start. session
   is the -S name, "" when the run is unnamed. Returns 0 with *id_result
   set, -1 on a system error, -2 when no slot is free. */
int job_spawn (const char *command, int *id_result, const char *confine_root, int confine,
               const char *session);

#endif
