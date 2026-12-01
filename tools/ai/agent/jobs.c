#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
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

/* The /tmp job-log directory: one per user — the uid when USER is
   unset, which splits /tmp the same way. Private to that user, since
   /tmp is world-listable and job output is command output. */
static void
job_tmp_directory (char *directory, size_t capacity)
{
  char fallback[32];
  const char *user = getenv ("USER");

  if (user == NULL || user[0] == 0)
    {
      snprintf (fallback, sizeof (fallback), "%u", (unsigned) getuid ());
      user = fallback;
    }
  snprintf (directory, capacity, "/tmp/ai-jobs-%s", user);
}

/* The log file for one job: a named session keeps its job logs beside
   its transcript history in ~/.ai/jobs/<name>-<pid>.log, and an unnamed
   run shares /tmp/ai-jobs-<user>/<pid>.log. The child's pid is the
   unique id — the number the paused and resume messages already print —
   so jobs of concurrent agents never collide on a name. A named session
   without HOME lands in the /tmp form but keeps the session prefix. The
   session name is a plain filename part by the valid_session_name rule,
   so it is used as-is. */
static void
job_log_path (char *path, size_t capacity, const char *session, pid_t worker)
{
  char directory[PATH_MAX + 16];
  const char *home = getenv ("HOME");
  int named = session != NULL && session[0] != 0;

  if (named && home != NULL && home[0] != 0)
    {
      snprintf (directory, sizeof (directory), "%s/.ai", home);
      mkdir (directory, 0777);
      snprintf (directory, sizeof (directory), "%s/.ai/jobs", home);
      mkdir (directory, 0777);
      snprintf (path, capacity, "%s/%s-%d.log", directory, session, (int) worker);
      return;
    }
  job_tmp_directory (directory, sizeof (directory));
  mkdir (directory, 0700);
  if (named)
    snprintf (path, capacity, "%s/%s-%d.log", directory, session, (int) worker);
  else
    snprintf (path, capacity, "%s/%d.log", directory, (int) worker);
}

int
job_spawn (const char *command, int *id_result, const char *confine_root, int confine,
           const char *session)
{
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
  id = ++job_sequence;
  /* Opened before the landlock sandbox so the confine cannot deny it:
     the child's stdin is EOF, not the agent's input. */
  null_fd = open ("/dev/null", O_RDONLY);
  if (null_fd < 0)
    return -1;
  child = fork ();
  if (child < 0)
    {
      close (null_fd);
      return -1;
    }
  if (child == 0)
    {
      struct sigaction action;
      char log_path[PATH_MAX + 32];
      int log_fd;

      memset (&action, 0, sizeof (action));
      action.sa_handler = SIG_DFL;
      sigaction (SIGINT, &action, NULL);
      sigaction (SIGTERM, &action, NULL);
      /* Own session and process group: the child never holds the agent's
         controlling terminal, so a tty read cannot steal agent input,
         and a fresh fork is never a session or group leader, so this
         cannot fail. */
      setsid ();
      /* The log's name is this child's pid, which exists only after the
         fork, so the child opens the file itself — still before the
         landlock sandbox below, so a scoped workspace cannot deny it. */
      job_log_path (log_path, sizeof (log_path), session, getpid ());
      log_fd = open (log_path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
      if (log_fd < 0)
        {
          /* The job outlives any one log destination: the output falls
             back to /dev/null and the human is told on the agent's
             stderr, which this child still holds. */
          dprintf (STDERR_FILENO, "[job] cannot open log %s: %s\n", log_path, strerror (errno));
          log_fd = open ("/dev/null", O_WRONLY);
          if (log_fd < 0)
            _exit (126);
        }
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
        landlock_apply (confine_root);
      execl ("/bin/sh", "sh", "-c", command, (char *)NULL);
      _exit (127);
    }
  close (null_fd);
  memset (slot, 0, sizeof (*slot));
  slot->used = 1;
  slot->id = id;
  slot->pid = child;
  snprintf (slot->command, sizeof (slot->command), "%s", command);
  /* The same computation the child ran with getpid(), so the recorded
     path names the file the child is appending to. */
  job_log_path (slot->log_path, sizeof (slot->log_path), session, child);
  slot->started = time (NULL);
  slot->state = JOB_RUNNING;
  *id_result = id;
  return 0;
}

int
jobs_clean_logs (void)
{
  char directories[2][PATH_MAX + 16];
  const char *home = getenv ("HOME");
  int removed = 0;
  int root;

  directories[0][0] = 0;
  if (home != NULL && home[0] != 0)
    snprintf (directories[0], sizeof (directories[0]), "%s/.ai/jobs", home);
  job_tmp_directory (directories[1], sizeof (directories[1]));
  for (root = 0; root < 2; root++)
    {
      DIR *directory = opendir (directories[root]);
      struct dirent *entry;

      if (directory == NULL)
        continue;
      while ((entry = readdir (directory)) != NULL)
        {
          char path[PATH_MAX + 32];
          size_t length = strlen (entry->d_name);

          if (length < 5 || strcmp (entry->d_name + length - 4, ".log") != 0)
            continue;
          if (snprintf (path, sizeof (path), "%s/%s", directories[root], entry->d_name)
              >= (int)sizeof (path))
            continue;
          if (unlink (path) == 0)
            removed++;
        }
      closedir (directory);
    }
  print_formatted ("[%d job log%s cleaned]\n", removed, removed == 1 ? "" : "s");
  return removed;
}
