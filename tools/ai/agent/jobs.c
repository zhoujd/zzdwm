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
            if (buffer_append_formatted (&summary, "%sjob %d: paused after %lds: %s",
                                         printed == 1 ? "" : "\n", jobs[index].id, elapsed,
                                         jobs[index].command)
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
          jobs[index].state = JOB_PAUSED;
          {
            char label[80];

            snprintf (label, sizeof (label), "[job %d paused] by signal %d after %lds: ",
                      jobs[index].id, WSTOPSIG (status),
                      (long)(time (NULL) - jobs[index].started));
            print_labeled_data (label, jobs[index].command);
          }
          changed = 1;
        }
      else if (WIFCONTINUED (status))
        {
          jobs[index].state = JOB_RUNNING;
          {
            char label[80];

            snprintf (label, sizeof (label), "[job %d resumed] after %lds: ", jobs[index].id,
                      (long)(time (NULL) - jobs[index].started));
            print_labeled_data (label, jobs[index].command);
          }
          changed = 1;
        }
      else
        {
          if (WIFEXITED (status))
            jobs[index].exit_status = WEXITSTATUS (status);
          else if (WIFSIGNALED (status))
            jobs[index].exit_status = 128 + WTERMSIG (status);
          else
            jobs[index].exit_status = 1;
          jobs[index].finished = time (NULL);
          jobs[index].state = JOB_EXITED;
          {
            char label[80];

            snprintf (label, sizeof (label), "[job %d exited] status %d after %lds: ",
                      jobs[index].id, jobs[index].exit_status,
                      (long)(jobs[index].finished - jobs[index].started));
            print_labeled_data (label, jobs[index].command);
          }
          changed = 1;
        }
    }
  if (changed)
    print_jobs_status ();
}

void
job_terminate (Job *job)
{
  int status = 0;
  time_t deadline = time (NULL) + 1;

  /* SIGCONT first so a job-control-stopped child actually runs the
     SIGTERM: a stopped process holds SIGTERM pending and only SIGKILL
     gets through, which burns the grace second and reports 137 instead
     of 143. The direct kill alongside the group kill covers the instant
     before the child's setsid() gives it a group of its own. */
  kill (-job->pid, SIGCONT);
  kill (job->pid, SIGCONT);
  kill (-job->pid, SIGTERM);
  kill (job->pid, SIGTERM);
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
  kill (-job->pid, SIGKILL);
  kill (job->pid, SIGKILL);
  while (waitpid (job->pid, &status, 0) < 0 && errno == EINTR)
    ;
finished:
  if (WIFEXITED (status))
    job->exit_status = WEXITSTATUS (status);
  else if (WIFSIGNALED (status))
    job->exit_status = 128 + WTERMSIG (status);
  job->finished = time (NULL);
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
