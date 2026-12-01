#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "jobs.h"
#include "landlock.h"
#include "util.h"

static Job jobs[MAX_JOBS];
static int job_sequence;

Job *
job_by_id (int id)
{
  size_t index;

  for (index = 0; index < MAX_JOBS; index++)
    if (jobs[index].used && jobs[index].id == id)
      return &jobs[index];
  return NULL;
}

const char *
job_state_name (const Job *job)
{
  return job->state == JOB_RUNNING   ? "running"
         : job->state == JOB_PAUSED  ? "paused"
         : job->state == JOB_STOPPED ? "stopped"
                                     : "exited";
}

int
jobs_list (char *listing, size_t capacity)
{
  Buffer summary = { listing, capacity, 0 };
  int printed = 0;
  size_t index;

  for (index = 0; index < MAX_JOBS; index++)
    if (jobs[index].used)
      {
        long elapsed = (long)(time (NULL) - jobs[index].started);
        const char *state = job_state_name (&jobs[index]);

        printed++;
        {
          char label[80];

          snprintf (label, sizeof (label), "[job %d] %s, %lds: ", jobs[index].id, state, elapsed);
          print_labeled_data (label, jobs[index].command);
        }
        if (jobs[index].state == JOB_RUNNING)
          {
            if (buffer_append_formatted (&summary, "%sjob %d: running for %lds: %s",
                                         printed == 1 ? "" : "\n", jobs[index].id, elapsed,
                                         jobs[index].command)
                < 0)
              break;
          }
        else if (jobs[index].state == JOB_PAUSED)
          {
            if (buffer_append_formatted (&summary, "%sjob %d: paused after %lds, pid %d: %s",
                                         printed == 1 ? "" : "\n", jobs[index].id, elapsed,
                                         jobs[index].pid, jobs[index].command)
                < 0)
              break;
          }
        else if (buffer_append_formatted (&summary, "%sjob %d: %s after %lds, exit status %d: %s",
                                          printed == 1 ? "" : "\n", jobs[index].id, state, elapsed,
                                          jobs[index].exit_status, jobs[index].command)
                 < 0)
          break;
      }
  listing[summary.length < capacity ? summary.length : capacity - 1] = 0;
  return printed;
}

void
print_jobs_status (void)
{
  size_t index;
  int running = 0;
  int paused = 0;
  long longest = 0;

  for (index = 0; index < MAX_JOBS; index++)
    if (jobs[index].used)
      {
        if (jobs[index].state == JOB_RUNNING)
          {
            long elapsed = (long)(time (NULL) - jobs[index].started);

            running++;
            if (elapsed > longest)
              longest = elapsed;
          }
        else if (jobs[index].state == JOB_PAUSED)
          paused++;
      }
  if (running > 0 && paused > 0)
    print_formatted ("[jobs] %d running, %d paused (longest %lds)\n", running, paused, longest);
  else if (running > 0)
    print_formatted ("[jobs] %d running (longest %lds)\n", running, longest);
  else if (paused > 0)
    print_formatted ("[jobs] %d paused\n", paused);
  else
    print_formatted ("[jobs] none\n");
}

/* Decode a wait status into the job's exit-status convention — the
   child's exit code, 128+signal for a signal death — and stamp the
   finish time; 1 covers a status that reported neither, so a stale
   value never survives. The caller picks the resulting state. */
static void
job_record_exit (Job *job, int status)
{
  if (WIFEXITED (status))
    job->exit_status = WEXITSTATUS (status);
  else if (WIFSIGNALED (status))
    job->exit_status = 128 + WTERMSIG (status);
  else
    job->exit_status = 1;
  job->finished = time (NULL);
}

/* Every job event prints one labeled-data line the same way: the event
   in brackets, its detail (when there is one), the elapsed seconds,
   then the command. */
static void
job_announce (const Job *job, const char *event, const char *detail)
{
  char label[80];

  if (detail != NULL)
    snprintf (label, sizeof (label), "[job %d %s] %s after %lds: ", job->id, event, detail,
              (long)(time (NULL) - job->started));
  else
    snprintf (label, sizeof (label), "[job %d %s] after %lds: ", job->id, event,
              (long)(time (NULL) - job->started));
  print_labeled_data (label, job->command);
}

void
reap_jobs (void)
{
  size_t index;
  int changed = 0;

  for (index = 0; index < MAX_JOBS; index++)
    {
      int status;

      if (!jobs[index].used
          || (jobs[index].state != JOB_RUNNING && jobs[index].state != JOB_PAUSED))
        continue;
      /* WUNTRACED and WCONTINUED make job-control stops and resumes
         visible too, so a stopped job stays a tracked paused job rather
         than an invisible one the agent can only lose. */
      if (waitpid (jobs[index].pid, &status, WNOHANG | WUNTRACED | WCONTINUED)
          != jobs[index].pid)
        continue;
      if (WIFSTOPPED (status))
        {
          char detail[24];

          jobs[index].state = JOB_PAUSED;
          snprintf (detail, sizeof (detail), "by signal %d", WSTOPSIG (status));
          job_announce (&jobs[index], "paused", detail);
          changed = 1;
        }
      else if (WIFCONTINUED (status))
        {
          jobs[index].state = JOB_RUNNING;
          job_announce (&jobs[index], "resumed", NULL);
          changed = 1;
        }
      else
        {
          char detail[24];

          job_record_exit (&jobs[index], status);
          jobs[index].state = JOB_EXITED;
          snprintf (detail, sizeof (detail), "status %d", jobs[index].exit_status);
          job_announce (&jobs[index], "exited", detail);
          changed = 1;
        }
    }
  if (changed)
    print_jobs_status ();
}

/* Signal a job's process group, which every member sees; the direct
   fallback covers only the instant before the child's setsid() gives it
   a group of its own, so a group-holding child is never signaled
   twice. */
static void
job_signal (pid_t pid, int number)
{
  if (kill (-pid, number) < 0 && errno == ESRCH)
    kill (pid, number);
}

void
job_terminate (Job *job)
{
  int status = 0;
  time_t deadline = time (NULL) + 1;

  /* SIGCONT first so a job-control-stopped child actually runs the
     SIGTERM: a stopped process holds SIGTERM pending and only SIGKILL
     gets through, which burns the grace second and reports 137 instead
     of 143. */
  job_signal (job->pid, SIGCONT);
  job_signal (job->pid, SIGTERM);
  while (time (NULL) < deadline)
    {
      if (waitpid (job->pid, &status, WNOHANG | WUNTRACED | WCONTINUED) == job->pid)
        {
          /* A stop or resume event is not an exit; keep waiting. */
          if (!WIFSTOPPED (status) && !WIFCONTINUED (status))
            goto finished;
        }
      usleep (50000);
    }
  job_signal (job->pid, SIGKILL);
  while (waitpid (job->pid, &status, 0) < 0 && errno == EINTR)
    ;
finished:
  job_record_exit (job, status);
  job->state = JOB_STOPPED;
}

void
jobs_shutdown (void)
{
  size_t index;
  int stopped = 0;

  for (index = 0; index < MAX_JOBS; index++)
    if (jobs[index].used
        && (jobs[index].state == JOB_RUNNING || jobs[index].state == JOB_PAUSED))
      {
        job_terminate (&jobs[index]);
        stopped++;
      }
  if (stopped > 0)
    print_formatted ("[%d job%s stopped]\n", stopped, stopped == 1 ? "" : "s");
}

/* Lift a descriptor past 0-2 before the wiring dup2s: an agent started
   with its standard descriptors closed gets low open() results, and
   then one dup2's target is another's source, leaving the job with
   /dev/null where its log belonged. */
static int
job_relocate_fd (int fd)
{
  int moved;

  if (fd > STDERR_FILENO)
    return fd;
  moved = fcntl (fd, F_DUPFD, STDERR_FILENO + 1);
  if (moved < 0)
    return fd;
  close (fd);
  return moved;
}

int
job_spawn (const char *command, int *id_result, const char *log_root, int confine)
{
  char log_directory[PATH_MAX + 16];
  char log_path[PATH_MAX + 32];
  int log_fd;
  int null_fd;
  pid_t child;
  int id;
  size_t index;
  Job *slot = NULL;
  Job *oldest_finished = NULL;

  for (index = 0; index < MAX_JOBS; index++)
    {
      if (!jobs[index].used)
        {
          slot = &jobs[index];
          break;
        }
      if ((jobs[index].state == JOB_EXITED || jobs[index].state == JOB_STOPPED)
          && (oldest_finished == NULL || jobs[index].finished < oldest_finished->finished))
        oldest_finished = &jobs[index];
    }
  if (slot == NULL)
    {
      if (oldest_finished == NULL)
        return -2;
      slot = oldest_finished;
    }
  snprintf (log_directory, sizeof (log_directory), "%s/.ai/jobs", log_root);
  mkdir (log_root, 0777);
  snprintf (log_path, sizeof (log_path), "%s/.ai", log_root);
  mkdir (log_path, 0777);
  mkdir (log_directory, 0777);
  id = ++job_sequence;
  snprintf (log_path, sizeof (log_path), "%s/%d.log", log_directory, id);
  log_fd = open (log_path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
  if (log_fd < 0)
    return -1;
  /* Opened before the landlock sandbox so the confine cannot deny it:
     the child's stdin is EOF, not the agent's input. */
  null_fd = open ("/dev/null", O_RDONLY);
  if (null_fd < 0)
    {
      close (log_fd);
      return -1;
    }
  child = fork ();
  if (child < 0)
    {
      close (log_fd);
      close (null_fd);
      return -1;
    }
  if (child == 0)
    {
      struct sigaction action;

      memset (&action, 0, sizeof (action));
      action.sa_handler = SIG_DFL;
      sigaction (SIGINT, &action, NULL);
      sigaction (SIGTERM, &action, NULL);
      /* Own session and process group: the child never holds the agent's
         controlling terminal, so a tty read cannot steal agent input,
         and a fresh fork is never a session or group leader, so this
         cannot fail. */
      setsid ();
      null_fd = job_relocate_fd (null_fd);
      log_fd = job_relocate_fd (log_fd);
      dup2 (null_fd, STDIN_FILENO);
      dup2 (log_fd, STDOUT_FILENO);
      dup2 (log_fd, STDERR_FILENO);
      if (null_fd != STDIN_FILENO)
        close (null_fd);
      if (log_fd != STDOUT_FILENO && log_fd != STDERR_FILENO)
        close (log_fd);
      /* Same rule as run_command children: scoped workspaces confine the
         executed tree; the human-approved start does not lift it. */
      if (confine)
        landlock_apply (log_root);
      execl ("/bin/sh", "sh", "-c", command, (char *)NULL);
      _exit (127);
    }
  close (log_fd);
  close (null_fd);
  memset (slot, 0, sizeof (*slot));
  slot->used = 1;
  slot->id = id;
  slot->pid = child;
  snprintf (slot->command, sizeof (slot->command), "%s", command);
  snprintf (slot->log_path, sizeof (slot->log_path), "%s", log_path);
  slot->started = time (NULL);
  slot->state = JOB_RUNNING;
  *id_result = id;
  return 0;
}
