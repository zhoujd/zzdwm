/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cli.h"
#include "def.h"
#include "landlock.h"
#include "roots.h"
#include "run.h"
#include "session.h"
#include <string.h>

#include "state.h"
#include "steering.h"
#include "util.h"

/* The Makefile hands every header to the compiler on its own, where musl
   hides PATH_MAX from a bare -std=c11 unit; glibc always defines it. */
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* Set while a shell-mode `!` command runs: the human typed it directly, so
   workspace scoping must not confine it. */
static int shell_direct;

/* Execution scoping, registered once at startup and never changed. */
static const char *workspace_directory;
static const char *workspace_root;
static int command_timeout = 600;
static int landlock_enabled = 1;
static RunMessageSink message_sink;

void
run_set_workspace (const char *directory, const char *root)
{
  workspace_directory = directory;
  workspace_root = root;
}

void
run_set_timeout (int seconds)
{
  command_timeout = seconds;
}

void
run_set_landlock (int enabled)
{
  landlock_enabled = enabled;
}

void
run_set_message_sink (RunMessageSink sink)
{
  message_sink = sink;
}

int
run_shell_direct (void)
{
  return shell_direct;
}

/* Echo one chunk to the terminal (with control bytes visible) and keep
   its tail in the capture buffer, sliding earlier bytes out once it
   fills. Under /quiet the echo is the part that folds away: the capture
   records every byte either way — the model's tail comes from it — but
   the screen skips the stream. Shell-mode commands the human typed
   always print in full. A quiet caller (the staged summary captured
   above a commit approval) folds the stream too: painting the raw diff
   over the prompt it feeds would defeat the point of the quiet twin. */
static int
capture_chunk (const char *chunk, ssize_t received, char *output, size_t capacity, size_t *captured,
               size_t *dropped, int quiet)
{
  size_t amount = (size_t)received;

  if (!quiet && (!print_quiet () || shell_direct) && write_sanitized (chunk, (size_t)received) < 0)
    return -1;
  /* Keep the tail: once the buffer fills, slide it so the model sees the
     end of the output, where errors usually are. A single read never
     exceeds sizeof(chunk), far below capacity. */
  if (amount > capacity)
    amount = capacity;
  if (*captured + amount > capacity)
    {
      size_t shift = *captured + amount - capacity;

      *dropped += shift;
      memmove (output, output + shift, *captured - shift);
      *captured -= shift;
    }
  memcpy (output + *captured, chunk, amount);
  *captured += amount;
  return 0;
}

/* Escalate a child that outlived its deadline. SIGCONT first, so a
   job-control-stopped child actually runs the SIGTERM instead of
   holding it pending for the SIGKILL: that burns the grace second and
   reports 137 where 143 is the truth. */
static void
terminate_timed_out_child (pid_t child)
{
  kill (-child, SIGCONT);
  kill (-child, SIGTERM);
  sleep (1);
  kill (-child, SIGKILL);
}

/* The forked child for a shell command: default signals, its own
   process group, the pipe wired to stdout and stderr, the landlock
   bounds, and then the shell itself. Never returns. */
static void
spawn_command_child (int pipe_fds[2], const char *command)
{
  struct sigaction action;

  memset (&action, 0, sizeof (action));
  action.sa_handler = SIG_DFL;
  sigaction (SIGINT, &action, NULL);
  sigaction (SIGTERM, &action, NULL);
  setpgid (0, 0);
  close (pipe_fds[0]);
  dup2 (pipe_fds[1], STDOUT_FILENO);
  dup2 (pipe_fds[1], STDERR_FILENO);
  if (pipe_fds[1] != STDOUT_FILENO && pipe_fds[1] != STDERR_FILENO)
    close (pipe_fds[1]);
  /* The lexical filter only inspected the command string; Landlock
     bounds what the executed tree can actually touch. A failure here
     already printed a warning and the command still runs scoped by
     the lexical filter alone. Shell-mode commands skip both filters:
     the human typed them, exactly like --full-access. */
  if (workspace_directory != NULL && !full_access && !shell_direct && landlock_enabled)
    landlock_apply (workspace_root);
  execl ("/bin/sh", "sh", "-c", command, (char *)NULL);
  _exit (127);
}

/* The quiet twin of run_command: the same fork, capture, timeout, and
   exit-status behavior, but none of the live-steering window or the
   [command output] rows. A helper that inspects the workspace — the
   staged summary rendered above a commit approval — must not paint
   over the very prompt it feeds. */
static int
run_command_capture (const char *command, char *output, size_t capacity, size_t *output_length,
                     size_t *dropped_length, int *exit_status, int *timed_out, int quiet)
{
  int pipe_fds[2];
  pid_t child;
  time_t deadline = command_timeout > 0 ? time (NULL) + command_timeout : 0;
  size_t captured = 0;
  size_t dropped = 0;
  int status = 0;
  int have_status = 0;
  struct pollfd descriptor;

  *timed_out = 0;

  if (pipe2 (pipe_fds, O_CLOEXEC) < 0)
    return -1;
  /* Only the parent's read end polls; the child's dup2'd stdout stays
     blocking, so a full pipe applies backpressure instead of failing
     the command's writes mid-stream. */
  if (fcntl (pipe_fds[0], F_SETFL, O_NONBLOCK) < 0)
    {
      close (pipe_fds[0]);
      close (pipe_fds[1]);
      return -1;
    }
  interrupted = 0;
  child = fork ();
  if (child < 0)
    {
      close (pipe_fds[0]);
      close (pipe_fds[1]);
      return -1;
    }
  if (child == 0)
    spawn_command_child (pipe_fds, command);
  setpgid (child, child);
  close (pipe_fds[1]);
  descriptor.fd = pipe_fds[0];
  descriptor.events = POLLIN;
  if (!quiet)
    {
      steering_begin_live_input ();
      print_formatted ("[live steering active]\n");
      print_formatted (!print_quiet () || shell_direct ? "[command output]\n" : "[command output folded]\n");
    }
  for (;;)
    {
      char chunk[2048];
      ssize_t received;
      int poll_result;

      if (interrupted)
        kill (-child, SIGINT);
      poll_result = poll (&descriptor, 1, 100);
      if (poll_result < 0)
        {
          if (errno == EINTR)
            continue;
          break;
        }
      steering_poll_live_input ();
      if (poll_result > 0 && (descriptor.revents & (POLLIN | POLLHUP)))
        {
          received = read (pipe_fds[0], chunk, sizeof (chunk));
          if (received > 0)
            {
              if (capture_chunk (chunk, received, output, capacity, &captured, &dropped, quiet) < 0)
                break;
            }
          else if (received == 0)
            break;
          else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            break;
        }
      /* WUNTRACED and WCONTINUED make job-control stops and resumes
         visible too; a stop or resume is not an exit, so those keep
         waiting exactly like a live child. */
      if (waitpid (child, &status, WNOHANG | WUNTRACED | WCONTINUED) == child
          && !WIFSTOPPED (status) && !WIFCONTINUED (status))
        {
          /* The child is gone, but its last writes can still be buffered
             in the pipe; drain them so the captured tail keeps the true
             end of the output. The pipe is non-blocking, and a detached
             descendant may keep the write end open, so stop at the first
             dry read instead of waiting for EOF — and cap the effort, so
             a descendant that floods the pipe cannot pin the loop. */
          int rounds = 256;

          while (rounds-- > 0)
            {
              received = read (pipe_fds[0], chunk, sizeof (chunk));
              if (received < 0 && errno == EINTR)
                continue;
              if (received <= 0)
                break;
              if (capture_chunk (chunk, received, output, capacity, &captured, &dropped, quiet) < 0)
                break;
            }
          have_status = 1;
          break;
        }
      if (command_timeout > 0 && time (NULL) >= deadline)
        {
          terminate_timed_out_child (child);
          waitpid (child, &status, 0);
          have_status = 1;
          *timed_out = 1;
          print_line_break ();
          print_formatted ("[command timed out after %d seconds]\n", command_timeout);
          /* A command timeout is a recoverable tool result, not a run
             failure: the model can retry as a job (its start action is exempt
             from -t), so this must not touch agent_exit_status — a
             one-shot run would otherwise end here without the model
             ever seeing the timeout it is positioned to recover from.
             API timeouts stay fatal through the transport path. */
          break;
        }
    }
  while (!have_status && waitpid (child, &status, 0) < 0 && errno == EINTR)
    ;
  if (!quiet)
    {
      /* End live input only after the line break: the queued-steering
         notice ending prints must start on its own row, not glue onto a
         command tail the output left mid-line — command output often
         ends without a newline, and the glued prefix then defeats the
         TUI's notice swallow. The request wait path keeps this order for
         the same reason. */
      print_line_break ();
      steering_end_live_input ();
      print_formatted ("[live steering inactive]\n");
    }
  close (pipe_fds[0]);
  if (WIFEXITED (status))
    *exit_status = WEXITSTATUS (status);
  else if (WIFSIGNALED (status))
    *exit_status = 128 + WTERMSIG (status);
  else
    *exit_status = 1;
  *output_length = captured;
  *dropped_length = dropped;
  output[captured] = 0;
  if (!quiet && print_quiet () && !shell_direct)
    {
      char state[48];

      snprintf (state, sizeof (state), "exit status %d", *exit_status);
      print_folded_output (dropped + captured, state);
    }
  return 0;
}

int
run_command (const char *command, char *output, size_t capacity, size_t *output_length, size_t *dropped_length,
             int *exit_status, int *timed_out)
{
  return run_command_capture (command, output, capacity, output_length, dropped_length, exit_status,
                              timed_out, 0);
}

/* The staged summary a commit approval shows: run the read-only
   `git diff --cached --stat` through the quiet capture path, reduce
   the output to its last line — the "N files changed, ..." tally —
   and append the command that produced it, so the approval line
   carries what the commit would land. Any failure leaves `buffer`
   empty: no git, not a repository, nothing staged, a spawn error —
   a missing stat never blocks or delays the approval. */
void
run_commit_stat_line (char *buffer, size_t capacity)
{
  char output[4096];
  const char *last;
  size_t length = 0;
  size_t dropped = 0;
  int status = 0;
  int timed_out = 0;

  buffer[0] = 0;
  if (run_command_capture ("git diff --cached --stat", output, sizeof (output), &length, &dropped,
                           &status, &timed_out, 1)
      < 0 || status != 0 || timed_out || length == 0)
    return;
  while (length > 0 && (output[length - 1] == '\n' || output[length - 1] == '\r'))
    output[--length] = 0;
  if (length == 0)
    return;
  last = strrchr (output, '\n');
  last = last != NULL ? last + 1 : output;
  /* git indents its tally line; the label already separates, so the
     leading space would double next to it. */
  while (last[0] == ' ' || last[0] == '\t')
    last++;
  if (last[0] == 0)
    return;
  snprintf (buffer, capacity, "%s (git diff --cached --stat)", last);
}

/* Resolve this executable once, so a task tool can re-exec the same static
   binary as a fresh subagent. */
static const char *
self_executable (void)
{
  static char path[PATH_MAX];
  static int resolved;

  if (!resolved)
    {
      ssize_t length = readlink ("/proc/self/exe", path, sizeof (path) - 1);

      if (length > 0)
        path[length] = 0;
      else
        path[0] = 0;
      resolved = 1;
    }
  return path[0] != 0 ? path : NULL;
}

/* Reserve the transcript a fresh delegation writes when a session is
   active: <store>/tasks/<stem>.t<n>.jsonl in the workspace's
   ~/.ai/projects store, <stem> from the session file's name and <n>
   the first index not already taken. The exclusive create is the
   reservation itself — concurrent children of one fan-out can never
   claim the same file — and the empty file is what the child resumes,
   appending one flushed record per line like any session.
   scan_sessions only ever sees top-level regular files, so these never
   surface as --continue or --list targets. Without a session, or when
   the store, its tasks directory, or the file cannot be made, the
   delegation runs unlogged exactly as before — and the workspace
   itself is never written to, which is the point of keeping delegated
   transcripts under ~/.ai with every other record the run keeps. The
   path is absolute and stays under MAX_PATH, because the child
   receives it as a --resume argument and a longer one would be a usage
   error there; a path that cannot fit means the delegation runs
   unlogged rather than broken. */
static void
reserve_task_transcript (char *path, size_t capacity)
{
  const char *store = session_store ();
  const char *target = session_target ();
  const char *slash;
  const char *base;
  char stem[97];
  size_t stem_length;
  int attempt;

  path[0] = 0;
  if (store == NULL)
    return;
  slash = strrchr (target, '/');
  base = slash != NULL ? slash + 1 : target;
  stem_length = strlen (base);
  if (stem_length > 6 && strcmp (base + stem_length - 6, ".jsonl") == 0)
    stem_length -= 6;
  if (stem_length == 0 || stem_length > sizeof (stem) - 1)
    return;
  memcpy (stem, base, stem_length);
  stem[stem_length] = 0;
  session_ensure_store ();
  /* The tasks tree carries the store's 0700 privacy: transcripts are
     per-user state, and a level that already exists keeps its
     permissions. */
  {
    char tasks[MAX_PATH];
    int length = snprintf (tasks, sizeof (tasks), "%s/tasks", store);

    if (length < 0 || (size_t) length >= sizeof (tasks))
      return;
    if (mkdir (tasks, 0700) < 0 && errno != EEXIST)
      return;
  }
  for (attempt = 0; attempt < 1024; attempt++)
    {
      int fd;
      int written = snprintf (path, capacity, "%s/tasks/%s.t%d.jsonl", store, stem, attempt);

      /* capacity bounds the slot buffer; MAX_PATH bounds what the
         child's --resume parser accepts. */
      if (written < 0 || (size_t) written >= capacity || written >= MAX_PATH)
        {
          path[0] = 0;
          return;
        }
      fd = open (path, O_WRONLY | O_CREAT | O_EXCL, 0666);
      if (fd >= 0)
        {
          close (fd);
          return;
        }
      if (errno != EEXIST)
        break;
    }
  path[0] = 0;
}

/* The forked subagent child: a fresh argv for this binary with the
   task prompt as a one-shot run, an empty stdin, and the pipe wired
   to stdout and stderr. Never returns. */
static void
spawn_task_child (int pipe_fds[2], const char *self, const char *prompt, const char *transcript)
{
  char *arguments[12];
  int count = 0;
  int null_fd;

  arguments[count++] = (char *) self;
  if (workspace_directory != NULL)
    {
      arguments[count++] = (char *) "-C";
      arguments[count++] = (char *) workspace_root;
    }
  if (full_access)
    arguments[count++] = (char *) "--full-access";
  else if (ui_mode)
    arguments[count++] = (char *) "--no-shell";
  /* The parent's --no-lisp-tools travels with the subagent so a
     delegated run keeps the built-in tool set only, mirroring how
     --no-shell limits it above. Subagents are one-shot runs, so the
     plugin auto-load applies to them too. */
  if (cli_no_lisp_tools ())
    arguments[count++] = (char *) "--no-lisp-tools";
  /* --no-vcs rides along independently of full access: the delegated
     child inherits the human-owns-history rule the parent promised,
     force mode included. */
  if (cli_no_vcs ())
    arguments[count++] = (char *) "--no-vcs";
  /* The reserved transcript, handed to the child as an explicit
     --resume target: the child appends its own conversation there, one
     record per line. The path is absolute in the store, so it holds
     whatever directory the child starts in, and parse_resume_flag
     accepts it because the child carries no session name of its own. */
  if (transcript != NULL)
    {
      arguments[count++] = (char *) "--resume";
      arguments[count++] = (char *) transcript;
    }
  arguments[count++] = (char *) "-exec";
  arguments[count++] = (char *) prompt;
  arguments[count] = NULL;
  setpgid (0, 0);
  null_fd = open ("/dev/null", O_RDONLY);
  if (null_fd >= 0)
    {
      dup2 (null_fd, STDIN_FILENO);
      if (null_fd != STDIN_FILENO)
        close (null_fd);
    }
  close (pipe_fds[0]);
  dup2 (pipe_fds[1], STDOUT_FILENO);
  dup2 (pipe_fds[1], STDERR_FILENO);
  if (pipe_fds[1] != STDOUT_FILENO && pipe_fds[1] != STDERR_FILENO)
    close (pipe_fds[1]);
  setenv ("AI_SUBAGENT", "1", 1);
  execv (self, arguments);
  _exit (127);
}

/* Subagent delegation: fork and re-exec this binary with the task prompt as
   a one-shot run. The child gets an empty context and the inherited AI_*
   environment plus AI_SUBAGENT=1 (no task tool, and no transcript of its
   own unless the parent reserved one in the store's tasks directory).
   Its stdout
   is captured tail-bounded like command output and also streamed live, so
   the human watches the run and — in terminal mode — sees the child's own
   approval prompts, which it reads from /dev/tty. Under the TUI no safe
   approval routing exists, so the child is dropped to --no-shell unless
   full access was granted. Unlike run_command, a timeout never sets the
   parent's exit status: a slow subtask is the model's problem, not a
   session failure.
   The task calls of one response fan out: each spawns into a table slot
   and runs concurrently up to MAX_PARALLEL_TASKS at a time, and the
   caller collects the results by draining the table. The first task of
   a batch keeps the untagged [task output] header so a single delegation
   reads exactly as before; the rest are numbered so interleaved streams
   stay tellable apart. A full table is drained before the next task
   spawns, so a delegation is never refused for lack of a slot. */
typedef struct
{
  ToolCall *call;           /* the delegating call; NULL marks a free slot */
  pid_t child;
  int fd;                   /* capture pipe read end, -1 after EOF */
  int sequence;             /* spawn order; 0 heads a batch, results hand off in it */
  int status;
  int have_status;          /* child reaped, result still pending handoff */
  int timed_out;
  time_t deadline;
  size_t captured;
  size_t dropped;
  char output[CAPTURE_SIZE + 1];
  char transcript[PATH_MAX]; /* reserved child transcript, empty when unlogged */
} TaskSlot;

static TaskSlot task_slots[MAX_PARALLEL_TASKS];
static int task_sequence;

static int
task_exit_status (const TaskSlot *slot)
{
  if (WIFEXITED (slot->status))
    return WEXITSTATUS (slot->status);
  if (WIFSIGNALED (slot->status))
    return 128 + WTERMSIG (slot->status);
  return 1;
}

/* A settled slot ends its live stream here: a timeout says so with the
   same line the sequential run printed, and quiet mode folds the tail. */
static void
finish_task_slot (TaskSlot *slot)
{
  char state[48];

  print_line_break ();
  if (slot->timed_out)
    {
      if (slot->sequence == 0)
        print_formatted ("[task timed out after %d seconds]\n", command_timeout);
      else
        print_formatted ("[task %d timed out after %d seconds]\n", slot->sequence + 1, command_timeout);
      print_line_break ();
    }
  if (print_quiet ())
    {
      snprintf (state, sizeof (state), "exit status %d", task_exit_status (slot));
      print_folded_output (slot->dropped + slot->captured, state);
    }
}

int
run_task_spawn (ToolCall *call, const char *prompt)
{
  const char *self = self_executable ();
  TaskSlot *slot = NULL;
  int pipe_fds[2];
  int occupied = 0;
  int index;
  pid_t child;

  if (self == NULL)
    return -1;
  for (index = 0; index < MAX_PARALLEL_TASKS; index++)
    if (task_slots[index].call != NULL)
      occupied++;
    else if (slot == NULL)
      slot = &task_slots[index];
  if (slot == NULL)
    return -1;
  if (pipe2 (pipe_fds, O_CLOEXEC) < 0)
    return -1;
  if (fcntl (pipe_fds[0], F_SETFL, O_NONBLOCK) < 0)
    {
      close (pipe_fds[0]);
      close (pipe_fds[1]);
      return -1;
    }
  /* Reserve the transcript before the fork: the child needs the path in
     its argv, and the slot keeps it for the result's pointer line. */
  slot->transcript[0] = 0;
  if (session_target ()[0] != 0)
    reserve_task_transcript (slot->transcript, sizeof (slot->transcript));
  child = fork ();
  if (child < 0)
    {
      close (pipe_fds[0]);
      close (pipe_fds[1]);
      return -1;
    }
  if (child == 0)
    spawn_task_child (pipe_fds, self, prompt,
                      slot->transcript[0] != 0 ? slot->transcript : NULL);
  setpgid (child, child);
  close (pipe_fds[1]);
  if (occupied == 0)
    {
      /* A fresh batch must not inherit an interrupt aimed at the previous
         command's child, and the stream tags start over. */
      interrupted = 0;
      task_sequence = 0;
    }
  slot->call = call;
  slot->child = child;
  slot->fd = pipe_fds[0];
  slot->sequence = task_sequence++;
  slot->status = 0;
  slot->have_status = 0;
  slot->timed_out = 0;
  slot->captured = 0;
  slot->dropped = 0;
  slot->deadline = command_timeout > 0 ? time (NULL) + command_timeout : 0;
  if (slot->sequence == 0)
    print_formatted (print_quiet () ? "[task output folded]\n" : "[task output]\n");
  else if (print_quiet ())
    print_formatted ("[task %d output folded]\n", slot->sequence + 1);
  else
    print_formatted ("[task %d output]\n", slot->sequence + 1);
  return 0;
}

int
run_task_wait (ToolCall **call, char *output, size_t capacity, size_t *output_length, size_t *dropped_length,
               int *exit_status, int *timed_out, const char **transcript)
{
  int index;

  *call = NULL;
  *output_length = 0;
  *dropped_length = 0;
  *exit_status = 0;
  *timed_out = 0;
  *transcript = NULL;
  for (;;)
    {
      struct pollfd descriptors[MAX_PARALLEL_TASKS];
      TaskSlot *watch[MAX_PARALLEL_TASKS];
      TaskSlot *chosen = NULL;
      int count = 0;
      int running = 0;
      int poll_result;

      /* Settled slots hand off in spawn order, so the results reach the
         conversation in the order the model asked for them. */
      for (index = 0; index < MAX_PARALLEL_TASKS; index++)
        {
          TaskSlot *slot = &task_slots[index];

          if (slot->call == NULL)
            continue;
          if (slot->have_status)
            {
              if (chosen == NULL || slot->sequence < chosen->sequence)
                chosen = slot;
            }
          else
            {
              running++;
              if (slot->fd >= 0)
                {
                  descriptors[count].fd = slot->fd;
                  descriptors[count].events = POLLIN;
                  descriptors[count].revents = 0;
                  watch[count] = slot;
                  count++;
                }
            }
        }
      if (chosen != NULL)
        {
          size_t room = capacity > 0 ? capacity - 1 : 0;
          size_t start = chosen->captured > room ? chosen->captured - room : 0;
          size_t length = chosen->captured - start;

          if (length > 0)
            memcpy (output, chosen->output + start, length);
          output[length] = 0;
          *call = chosen->call;
          *output_length = length;
          *dropped_length = chosen->dropped + start;
          *exit_status = task_exit_status (chosen);
          *timed_out = chosen->timed_out;
          *transcript = chosen->transcript[0] != 0 ? chosen->transcript : NULL;
          chosen->call = NULL;
          chosen->child = 0;
          return 1;
        }
      if (running == 0)
        return 0;
      /* Forward an interrupt to every live subagent group, like the
         single-task loop did for its one child. */
      if (interrupted)
        for (index = 0; index < MAX_PARALLEL_TASKS; index++)
          if (task_slots[index].call != NULL && !task_slots[index].have_status)
            kill (-task_slots[index].child, SIGINT);
      poll_result = poll (count > 0 ? descriptors : NULL, count, 100);
      if (poll_result < 0 && errno == EINTR)
        continue;
      if (poll_result > 0)
        for (index = 0; index < count; index++)
          {
            TaskSlot *slot = watch[index];
            char chunk[2048];
            ssize_t received;

            if (!(descriptors[index].revents & (POLLIN | POLLHUP)))
              continue;
            received = read (slot->fd, chunk, sizeof (chunk));
            if (received > 0)
              {
                if (capture_chunk (chunk, received, slot->output, CAPTURE_SIZE, &slot->captured,
                                   &slot->dropped, 0) < 0)
                  received = 0;
              }
            if (received == 0)
              {
                close (slot->fd);
                slot->fd = -1;
              }
            else if (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
              {
                close (slot->fd);
                slot->fd = -1;
              }
          }
      /* WUNTRACED and WCONTINUED make job-control stops and resumes
         visible too; a stop or resume is not an exit, so those keep
         waiting exactly like a live child. Each slot answers for its own
         deadline, so one slow subagent cannot time out another. */
      for (index = 0; index < MAX_PARALLEL_TASKS; index++)
        {
          TaskSlot *slot = &task_slots[index];
          int status;

          if (slot->call == NULL || slot->have_status)
            continue;
          if (waitpid (slot->child, &status, WNOHANG | WUNTRACED | WCONTINUED) == slot->child
              && !WIFSTOPPED (status) && !WIFCONTINUED (status))
            {
              /* Drain buffered last writes, like run_command's reaped pipe. */
              int rounds = 256;

              slot->status = status;
              slot->have_status = 1;
              while (rounds-- > 0 && slot->fd >= 0)
                {
                  ssize_t received;
                  char chunk[2048];

                  received = read (slot->fd, chunk, sizeof (chunk));
                  if (received < 0 && errno == EINTR)
                    continue;
                  if (received <= 0)
                    break;
                  if (capture_chunk (chunk, received, slot->output, CAPTURE_SIZE, &slot->captured,
                                     &slot->dropped, 0) < 0)
                    break;
                }
              if (slot->fd >= 0)
                {
                  close (slot->fd);
                  slot->fd = -1;
                }
              finish_task_slot (slot);
            }
          else if (command_timeout > 0 && time (NULL) >= slot->deadline)
            {
              terminate_timed_out_child (slot->child);
              waitpid (slot->child, &slot->status, 0);
              slot->have_status = 1;
              slot->timed_out = 1;
              if (slot->fd >= 0)
                {
                  close (slot->fd);
                  slot->fd = -1;
                }
              finish_task_slot (slot);
            }
        }
    }
}

int
run_task_slots_free (void)
{
  int free_slots = 0;
  int index;

  for (index = 0; index < MAX_PARALLEL_TASKS; index++)
    if (task_slots[index].call == NULL)
      free_slots++;
  return free_slots;
}

int
run_task_pending (void)
{
  return MAX_PARALLEL_TASKS - run_task_slots_free ();
}

/* The round failed or the human quit: the live subagents get the same
   hard stop a timed-out one gets, and their results die with the round
   rather than outliving it. */
void
run_task_cancel (void)
{
  int index;

  for (index = 0; index < MAX_PARALLEL_TASKS; index++)
    {
      TaskSlot *slot = &task_slots[index];

      if (slot->call == NULL)
        continue;
      if (!slot->have_status)
        {
          terminate_timed_out_child (slot->child);
          waitpid (slot->child, &slot->status, 0);
        }
      if (slot->fd >= 0)
        {
          close (slot->fd);
          slot->fd = -1;
        }
      print_line_break ();
      slot->call = NULL;
      slot->child = 0;
    }
}

/* Assemble the conversation record of a shell-mode command: what the human
   ran, the bounded output tail, and the exit status, tagged so the model can
   tell prompt-issued commands from its own tool calls. */
static int
build_shell_message (char *message, size_t capacity, const char *command, const char *output,
                     size_t output_length, size_t dropped, int timed_out, int status)
{
  Buffer body = { message, capacity, 0 };
  size_t tail = MODEL_OUTPUT_SIZE;
  size_t start = output_length > tail ? output_length - tail : 0;

  if (buffer_append_string (&body,
                            "HUMAN SHELL COMMAND (typed at the prompt with !, not a tool call):\n<bash-input>")
      < 0
      || append_xml_text (&body, command) < 0
      || buffer_append_string (&body, "</bash-input>\n<bash-output>\n") < 0)
    return -1;
  if (timed_out
      && buffer_append_formatted (&body, "[command timed out after %d seconds]\n", command_timeout) < 0)
    return -1;
  if (dropped > 0 && buffer_append_formatted (&body, "[... first %zu bytes dropped]\n", dropped) < 0)
    return -1;
  if (start != 0 && buffer_append_string (&body, "[output tail]\n") < 0)
    return -1;
  if (append_xml_escaped (&body, output + start, output_length - start) < 0
      || buffer_append_formatted (&body, "</bash-output>\n[exit status: %d]\n", status) < 0)
    return -1;
  message[body.length < capacity ? body.length : capacity - 1] = 0;
  return 0;
}

/* Shell mode: a submitted line starting with `!` runs the rest directly
   through the shell. The human typed it, so it needs no approval and no
   workspace scoping; the streamed output and exit status land in the
   conversation as context for the next request. */
void
run_shell_prompt (char *command)
{
  static char output[CAPTURE_SIZE + 1];
  static char message[MAX_COMMAND * 6 + MODEL_OUTPUT_SIZE * 6 + 256];
  size_t output_length = 0;
  size_t dropped_length = 0;
  int status = 0;
  int timed_out = 0;

  while (*command == ' ' || *command == '\t')
    command++;
  if (*command == 0)
    {
      print_formatted ("usage: ! <command> runs it here; its output joins the conversation\n");
      return;
    }
  print_labeled_data ("\n[shell command]: ", command);
  shell_direct = 1;
  if (run_command (command, output, CAPTURE_SIZE, &output_length, &dropped_length, &status, &timed_out) < 0)
    {
      shell_direct = 0;
      print_formatted ("error: cannot run command: %s\n", strerror (errno));
      return;
    }
  shell_direct = 0;
  if (timed_out)
    print_formatted ("[shell command timed out] exit status %d\n", status);
  else
    print_formatted ("[shell command completed] exit status %d\n", status);
  if (build_shell_message (message, sizeof (message), command, output, output_length, dropped_length,
                           timed_out, status)
      < 0)
    {
      print_formatted ("error: shell output cannot be represented within the bounded context\n");
      return;
    }
  if (message_sink (message) < 0)
    print_formatted ("error: shell output cannot fit in the conversation\n");
}

int
run_command_decision (ToolCall *call, int *run, char *steer, size_t steer_capacity)
{
  char choice[MAX_LINE];
  char trust_word[TRUSTED_PREFIX_LENGTH + 1];
  const char *trust_cursor;
  size_t trust_length;

  *run = 0;
  steer[0] = 0;
  /* The trust list first, before any prompt: a command whose first word
     the human already answered 't' to runs at once, with one line
     saying so. The caller's workspace check and the sandbox still run —
     trust skips the human, never the sandbox. Under full access this
     function is never reached, so the two cannot disagree. */
  if (trusted_prefix_matches (call->command) != NULL)
    {
      print_formatted ("[trusted] %s\n", call->command);
      *run = 1;
      return 0;
    }
  for (;;)
    {
      if (steering_read_interactive_line ("[a]llow, [e]dit, [s]teer without running, [n]o, [t]rust, [f]orce, [q]uit: ", choice,
                                 sizeof (choice))
          < 0)
        return -1;
      if (choice[0] == 'a' && choice[1] == 0)
        {
          *run = 1;
          return 0;
        }
      if (choice[0] == 'e' && choice[1] == 0)
        {
          if (steering_read_interactive_line ("[edited command]: ", call->command, sizeof (call->command)) < 0
              || call->command[0] == 0)
            continue;
          print_labeled_data ("[AI command edited to]: ", call->command);
          *run = 1;
          return 0;
        }
      if (choice[0] == 'f' && choice[1] == 0)
        {
          full_access = 1;
          print_formatted ("[force mode is now ON; commands run without approval]\n");
          *run = 1;
          return 0;
        }
      /* Between per-command `a` and all-or-nothing `f`: `t` records this
         command's first word and runs it now; later commands starting
         with that word — and nothing compound — run without prompting
         for the rest of the session. */
      if (choice[0] == 't' && choice[1] == 0)
        {
          trust_cursor = call->command;
          while (*trust_cursor == ' ' || *trust_cursor == '\t')
            trust_cursor++;
          trust_length = 0;
          while (trust_cursor[trust_length] != 0 && trust_cursor[trust_length] != ' '
                 && trust_cursor[trust_length] != '\t' && trust_length < TRUSTED_PREFIX_LENGTH)
            trust_length++;
          if (trust_length == 0)
            continue;
          if (trust_length == TRUSTED_PREFIX_LENGTH && trust_cursor[trust_length] != 0
              && trust_cursor[trust_length] != ' ' && trust_cursor[trust_length] != '\t')
            {
              print_formatted ("[trust] first word is too long; allowed this command only\n");
              *run = 1;
              return 0;
            }
          memcpy (trust_word, trust_cursor, trust_length);
          trust_word[trust_length] = 0;
          if (trusted_prefix_find (trust_word) >= 0)
            print_formatted ("[trust] %s is already trusted; running without prompting\n", trust_word);
          else if (trusted_prefix_count () >= TRUSTED_PREFIX_MAX)
            print_formatted ("[trust] list is full; allowed this command without adding\n");
          else
            {
              trusted_prefix_add (trust_word);
              print_formatted ("[trust] %s for this session; matching commands run without prompting\n",
                               trust_word);
            }
          *run = 1;
          return 0;
        }
      if (choice[0] == 's' && choice[1] == 0)
        {
          print_formatted (steering_multiline_keys_active () ? "Steering: C-J newline, Enter submit.\n"
                                                    : "Steering ends with an empty line.\n");
          if (steering_read_interactive_multiline ("[steer]: ", "[.....]: ", steer, steer_capacity) < 0 || steer[0] == 0)
            continue;
          return 0;
        }
      if ((choice[0] == 'n' || choice[0] == 'q') && choice[1] == 0)
        return choice[0] == 'q' ? -1 : 0;
      /* A whitelisted command line is not an answer but runs anyway —
         the decision is still pending, so the menu re-prompts after
         its notice. /force here flips the mode the same keystroke
         would flip at the [You] prompt. */
      if (run_steered_command (choice, strlen (choice)))
        continue;
     print_formatted ("Please answer a, e, s, n, t, f, or q.\n");
    }
}

int
run_patch_decision (int *run, char *steer, size_t steer_capacity)
{
  char choice[MAX_LINE];

  *run = 0;
  steer[0] = 0;
  for (;;)
    {
      if (steering_read_interactive_line ("[a]llow, [s]teer without applying, [n]o, [f]orce, [q]uit: ", choice,
                                 sizeof (choice))
          < 0)
        return -1;
      if (choice[0] == 'a' && choice[1] == 0)
        {
          *run = 1;
          return 0;
        }
      if (choice[0] == 'f' && choice[1] == 0)
        {
          full_access = 1;
          print_formatted ("[force mode is now ON; patches apply without approval]\n");
          *run = 1;
          return 0;
        }
      if (choice[0] == 's' && choice[1] == 0)
        {
          print_formatted (steering_multiline_keys_active () ? "Steering: C-J newline, Enter submit.\n"
                                                    : "Steering ends with an empty line.\n");
          if (steering_read_interactive_multiline ("[steer]: ", "[.....]: ", steer, steer_capacity) < 0 || steer[0] == 0)
            continue;
          return 0;
        }
      if ((choice[0] == 'n' || choice[0] == 'q') && choice[1] == 0)
        return choice[0] == 'q' ? -1 : 0;
      /* A whitelisted command line runs and the decision stays
         pending, so the menu re-prompts. */
      if (run_steered_command (choice, strlen (choice)))
        continue;
      print_formatted ("Please answer a, s, n, f, or q.\n");
    }
}

/* Stopping a job the human wanted running is also a decision, so it gets
   the same boundary as a patch: no edit option, the command is fixed. */
int
run_stop_decision (int *run, char *steer, size_t steer_capacity)
{
  char choice[MAX_LINE];

  *run = 0;
  steer[0] = 0;
  for (;;)
    {
      if (steering_read_interactive_line ("[a]llow, [s]teer without stopping, [n]o, [f]orce, [q]uit: ", choice,
                                 sizeof (choice))
          < 0)
        return -1;
      if (choice[0] == 'a' && choice[1] == 0)
        {
          *run = 1;
          return 0;
        }
      if (choice[0] == 'f' && choice[1] == 0)
        {
          full_access = 1;
          print_formatted ("[force mode is now ON; jobs stop without approval]\n");
          *run = 1;
          return 0;
        }
      if (choice[0] == 's' && choice[1] == 0)
        {
          print_formatted (steering_multiline_keys_active () ? "Steering: C-J newline, Enter submit.\n"
                                                    : "Steering ends with an empty line.\n");
          if (steering_read_interactive_multiline ("[steer]: ", "[.....]: ", steer, steer_capacity) < 0 || steer[0] == 0)
            continue;
          return 0;
        }
      if ((choice[0] == 'n' || choice[0] == 'q') && choice[1] == 0)
        return choice[0] == 'q' ? -1 : 0;
      /* A whitelisted command line runs and the decision stays
         pending, so the menu re-prompts. */
      if (run_steered_command (choice, strlen (choice)))
        continue;
      print_formatted ("Please answer a, s, n, f, or q.\n");
    }
}

int
run_post_execution_steer (char *steer, size_t capacity)
{
  char answer[MAX_LINE];

  for (;;)
    {
      if (!steering_available () || full_access)
        return 0;
      if (steering_read_interactive_line ("[s]teer before next AI request, Enter to continue, q quit: ", answer, sizeof (answer))
          < 0)
        return -1;
      if (answer[0] == 0)
        return 0;
      if (answer[0] == 'q' && answer[1] == 0)
        return -1;
      if (answer[0] == 's' && answer[1] == 0)
        {
          print_formatted (steering_multiline_keys_active () ? "Steering: C-J newline, Enter submit.\n"
                                                    : "Steering ends with an empty line.\n");
          if (steering_read_interactive_multiline ("[steer]: ", "[.....]: ", steer, capacity) < 0 || steer[0] == 0)
            continue;
          return 0;
        }
      /* A whitelisted command line typed here — /force between one
         request and the next, the moment a human is already at a
         break — runs and the menu re-prompts, where it used to die as
         an invalid answer with nothing but the TUI's [You] row
         suggesting it had been heard. */
      if (run_steered_command (answer, strlen (answer)))
        continue;
      print_formatted ("Please answer s, Enter, or q.\n");
    }
}

static int
normalize_scoped_path (const char *path, char *resolved, size_t capacity)
{
  char normalized[PATH_MAX];

  if (path[0] == '/')
    {
      if (realpath (path, resolved) != NULL)
        return 0;
      if (strlen (path) >= capacity)
        return -1;
      strcpy (resolved, path);
      return 0;
    }
  if (snprintf (normalized, sizeof (normalized), "%s/%s", workspace_root, path) >= (int)sizeof (normalized))
    return -1;
  if (realpath (normalized, resolved) != NULL)
    return 0;
  if (strlen (normalized) >= capacity)
    return -1;
  strcpy (resolved, normalized);
  return 0;
}

/* Nonzero when `resolved` names `root` itself or something under it;
   the same containment rule the file-tools confine applies, so a
   token inside any granted root passes the filter exactly as a
   workspace-relative one does. */
static int
resolved_inside (const char *root, const char *resolved)
{
  size_t length = strlen (root);

  if (length == 1 && root[0] == '/')
    return 1;
  if (strncmp (resolved, root, length) != 0)
    return 0;
  return resolved[length] == 0 || resolved[length] == '/';
}

static int
resolved_inside_any_root (const char *resolved)
{
  int index;

  for (index = 0; index < roots_count (); index++)
    if (resolved_inside (roots_path (index), resolved))
      return 1;
  return 0;
}

/* The lexical workspace filter: every `/`-absolute token must resolve
   inside the workspace root or one of the registered extra roots, and
   a `..` token must not escape them. The filter is operation-blind by
   design — it cannot tell `cat` from a redirect — so it grants
   read-write roots wholesale and leaves the mode split to the
   file-tools confine; Landlock bounds what an executed tree actually
   does. */
static int
contains_outside_path (const char *command)
{
  const char *start = command;
  char candidate[PATH_MAX];
  char resolved[PATH_MAX];

  while (*start != 0)
    {
      const char *end = start;
      int absolute = *start == '/';
      char first;
      const char *slash;

      while (*end != 0 && !isspace ((unsigned char)*end))
        end++;
      if (end > start)
        {
          size_t length = (size_t)(end - start);

          if (absolute)
            {
              if (length >= sizeof (candidate))
                return 1;
              memcpy (candidate, start, length);
              candidate[length] = 0;
              if (normalize_scoped_path (candidate, resolved, sizeof (resolved)) == 0
                  && !resolved_inside (workspace_root, resolved) && !resolved_inside_any_root (resolved))
                return 1;
            }
          else if (length >= 2 && strncmp (start, "..", 2) == 0)
            {
              if (snprintf (candidate, sizeof (candidate), "%s/%.*s", workspace_root, (int)length, start)
                  >= (int)sizeof (candidate))
                return 1;
              if (realpath (candidate, resolved) != NULL)
                {
                  if (!resolved_inside (workspace_root, resolved) && !resolved_inside_any_root (resolved))
                    return 1;
                }
              else
                {
                  slash = start + 2;
                  first = slash != end ? *slash : '/';
                  if (first == '/' || first == 0)
                    return 1;
                }
            }
        }
      start = *end == 0 ? end : end + 1;
    }
  return 0;
}

int
run_validate_workspace_command (const char *command)
{
  char granted[1024];

  if (workspace_directory == NULL || !contains_outside_path (command))
    return 0;
  roots_render_granted (granted, sizeof (granted), workspace_root);
  print_formatted ("Command blocked: it references a path outside the workspace scope; %s.\n", granted);
  return -1;
}

/* The --no-vcs guard's matcher: nonzero when a whitespace token "git"
   appears with commit, tag, or push as a later token of the same
   command — ';', '&', '|', and a newline start a fresh command, so a
   git seen before one cannot speak for what follows it. Lexical by
   design, the trusted-prefix shape: quoting can hide the verb from it
   and a literal argument named commit after the word git trips it,
   because it is a tripwire for a run that forgot the convention, not a
   sandbox. Landlock and the approval gate remain the boundary; this
   only keeps git history human. */
int
run_git_history_command (const char *command)
{
  const char *cursor = command;
  int seen_git = 0;

  while (*cursor != 0)
    {
      const char *word;
      size_t length;

      if (*cursor == ' ' || *cursor == '\t' || *cursor == '\r')
        {
          cursor++;
          continue;
        }
      if (*cursor == ';' || *cursor == '&' || *cursor == '|' || *cursor == '\n')
        {
          seen_git = 0;
          cursor++;
          continue;
        }
      word = cursor;
      length = 0;
      while (cursor[length] != 0 && cursor[length] != ' ' && cursor[length] != '\t'
             && cursor[length] != '\r' && cursor[length] != '\n'
             && cursor[length] != ';' && cursor[length] != '&' && cursor[length] != '|')
        length++;
      if (length == 3 && memcmp (word, "git", 3) == 0)
        seen_git = 1;
      else if (seen_git
               && ((length == 6 && memcmp (word, "commit", 6) == 0)
                   || (length == 3 && memcmp (word, "tag", 3) == 0)
                   || (length == 4 && memcmp (word, "push", 4) == 0)))
        return 1;
      cursor += length;
    }
  return 0;
}

/* The commit-convention gate's helpers. Lexical by design, the same
   trusted-prefix shape as run_git_history_command above: quoting can
   hide a footer from them and an innocent argument can trip them,
   because they are a tripwire for a run that forgot the conventions,
   not a sandbox. */

/* ASCII case-insensitive substring test. */
static int
contains_ignore_case (const char *haystack, const char *needle)
{
  size_t length = strlen (needle);

  if (length == 0)
    return 1;
  for (; *haystack != 0; haystack++)
    {
      size_t i;

      for (i = 0; i < length; i++)
        {
          char h = haystack[i];
          char n = needle[i];

          if (h >= 'A' && h <= 'Z')
            h = (char) (h - 'A' + 'a');
          if (n >= 'A' && n <= 'Z')
            n = (char) (n - 'A' + 'a');
          if (h != n)
            break;
        }
      if (i == length)
        return 1;
    }
  return 0;
}

/* Nonzero when some line of `command` begins — optional blanks
   allowed — with the robot emoji, the signature attribution line. */
static int
has_robot_emoji_line (const char *command)
{
  static const char emoji[] = "\xf0\x9f\xa4\x96";
  const char *line = command;

  while (line != NULL)
    {
      const char *cursor = line;

      while (*cursor == ' ' || *cursor == '\t')
        cursor++;
      if (memcmp (cursor, emoji, sizeof (emoji) - 1) == 0)
        return 1;
      line = strchr (line, '\n');
      if (line != NULL)
        line++;
    }
  return 0;
}

/* Nonzero when `command` would land an attribution footer in a commit
   message: a Co-Authored-By: line, "Generated with", or a robot emoji
   line. The message rides inside the command string, so this is a
   substring scan — a -F file message is out of reach by design. */
static int
command_has_attribution_footer (const char *command)
{
  if (contains_ignore_case (command, "co-authored-by:"))
    return 1;
  if (contains_ignore_case (command, "generated with"))
    return 1;
  return has_robot_emoji_line (command);
}

/* The commit-convention gate's matcher: RUN_COMMIT_CONVENTION_OK when
   `command` obeys the repo's landing conventions,
   RUN_COMMIT_CONVENTION_MERGE when a git token is followed by merge
   (rebases stay allowed — a rewrite, not a merge), and
   RUN_COMMIT_CONVENTION_ATTRIBUTION when a git commit in the command
   would carry an attribution footer. Pure matcher: the callers own
   the refusal text. */
int
run_commit_convention_violation (const char *command)
{
  const char *cursor = command;
  int seen_git = 0;
  int seen_commit = 0;

  while (*cursor != 0)
    {
      const char *word;
      size_t length;

      if (*cursor == ' ' || *cursor == '\t' || *cursor == '\r')
        {
          cursor++;
          continue;
        }
      if (*cursor == ';' || *cursor == '&' || *cursor == '|' || *cursor == '\n')
        {
          seen_git = 0;
          cursor++;
          continue;
        }
      word = cursor;
      length = 0;
      while (cursor[length] != 0 && cursor[length] != ' ' && cursor[length] != '\t'
             && cursor[length] != '\r' && cursor[length] != '\n'
             && cursor[length] != ';' && cursor[length] != '&' && cursor[length] != '|')
        length++;
      if (length == 3 && memcmp (word, "git", 3) == 0)
        seen_git = 1;
      else
        {
          if (seen_git && length == 5 && memcmp (word, "merge", 5) == 0)
            return RUN_COMMIT_CONVENTION_MERGE;
          if (seen_git && length == 6 && memcmp (word, "commit", 6) == 0)
            seen_commit = 1;
        }
      cursor += length;
    }
  if (seen_commit && command_has_attribution_footer (command))
    return RUN_COMMIT_CONVENTION_ATTRIBUTION;
  return RUN_COMMIT_CONVENTION_OK;
}

/* The landing report: one line at exit that answers "did it land?"
   without scrolling the transcript. The tally counts the history
   commands the run executed through the approval boundary — the same
   lexical walk as run_git_history_command above — and the tree state
   comes from one read-only probe. Failed and refused commands never
   count, so an optimistic model summary cannot inflate the line; the
   transcript already holds the detail. */

/* Longest commit subject the report quotes. */
#define LANDING_SUBJECT_MAX 72

static int landing_commits;
static int landing_tags;
static int landing_pushes;
static char landing_subject[LANDING_SUBJECT_MAX + 1];

/* Several exit paths can reach the report; the line prints once. */
static int landing_reported;

/* The tree probe's verdict: -1 unknown (no repository, or git did not
   answer), 0 clean, 1 dirty. */
static int landing_tree = -1;

/* Copy a commit message's first line into the tally: one surrounding
   quote pair peels off, and the cap keeps the line bounded whatever
   the command carried. */
static void
landing_set_subject (const char *start, size_t length)
{
  size_t index;

  if (length >= 2 && (start[0] == '"' || start[0] == '\'') && start[length - 1] == start[0])
    {
      start++;
      length -= 2;
    }
  if (length > LANDING_SUBJECT_MAX)
    length = LANDING_SUBJECT_MAX;
  for (index = 0; index < length; index++)
    landing_subject[index] = start[index];
  landing_subject[length] = 0;
}

/* Record the -m subject of a commit the run just executed. Lexical,
   the same trusted-prefix shape as the guard: it reads the message the
   command line itself carries, so a commit whose message comes from
   -F or an editor counts without one. */
static void
landing_note_subject (const char *rest)
{
  const char *cursor = rest;

  /* A later command after ';', '&', '|', or a newline owns its own
     -m. */
  while (*cursor != 0 && *cursor != ';' && *cursor != '&' && *cursor != '|' && *cursor != '\n')
    {
      const char *start;
      size_t length;

      if (*cursor == ' ' || *cursor == '\t' || *cursor == '\r')
        {
          cursor++;
          continue;
        }
      start = cursor;
      while (*cursor != 0 && *cursor != ' ' && *cursor != '\t' && *cursor != '\r'
             && *cursor != '\n' && *cursor != ';' && *cursor != '&' && *cursor != '|')
        cursor++;
      length = (size_t) (cursor - start);
      if (length >= 10 && memcmp (start, "--message=", 10) == 0)
        {
          landing_set_subject (start + 10, length - 10);
          return;
        }
      if (length == 2 && start[0] == '-' && start[1] == 'm')
        {
          char quote = 0;

          while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r')
            cursor++;
          if (*cursor == '"' || *cursor == '\'')
            quote = *cursor++;
          start = cursor;
          while (*cursor != 0 && *cursor != '\n' && *cursor != ';'
                 && *cursor != '&' && *cursor != '|'
                 && (quote == 0 ? (*cursor != ' ' && *cursor != '\t' && *cursor != '\r')
                                : *cursor != quote))
            cursor++;
          landing_set_subject (start, (size_t) (cursor - start));
          return;
        }
      if (length > 2 && start[0] == '-' && start[1] == 'm')
        {
          landing_set_subject (start + 2, length - 2);
          return;
        }
    }
}

/* Count one executed history command. The callers are the dispatch
   sites past the approval boundary: a terminal command that exited
   zero, a job that spawned. The walk mirrors run_git_history_command,
   so the verbs the guard refuses are exactly the verbs the tally
   counts when they run. */
void
run_landing_note (const char *command)
{
  const char *cursor = command;
  int seen_git = 0;

  while (*cursor != 0)
    {
      const char *word;
      size_t length;

      if (*cursor == ' ' || *cursor == '\t' || *cursor == '\r')
        {
          cursor++;
          continue;
        }
      if (*cursor == ';' || *cursor == '&' || *cursor == '|' || *cursor == '\n')
        {
          seen_git = 0;
          cursor++;
          continue;
        }
      word = cursor;
      length = 0;
      while (cursor[length] != 0 && cursor[length] != ' ' && cursor[length] != '\t'
             && cursor[length] != '\r' && cursor[length] != '\n'
             && cursor[length] != ';' && cursor[length] != '&' && cursor[length] != '|')
        length++;
      if (length == 3 && memcmp (word, "git", 3) == 0)
        seen_git = 1;
      else if (seen_git && length == 6 && memcmp (word, "commit", 6) == 0)
        {
          landing_commits++;
          landing_note_subject (cursor + length);
        }
      else if (seen_git && length == 3 && memcmp (word, "tag", 3) == 0)
        landing_tags++;
      else if (seen_git && length == 4 && memcmp (word, "push", 4) == 0)
        landing_pushes++;
      cursor += length;
    }
}

/* One read-only probe in the process's working directory — a -C run
   already sits in the workspace root. Anything but a clean exit 0
   (no repository, no git) leaves the verdict unknown and the line
   carries no tree state, silently. */
static void
landing_probe_tree (void)
{
  char chunk[512];
  FILE *pipe;
  size_t got;
  int status;

  pipe = popen ("git status --porcelain 2>/dev/null", "r");
  if (pipe == NULL)
    return;
  got = fread (chunk, 1, sizeof (chunk), pipe);
  status = pclose (pipe);
  if (WIFEXITED (status) && WEXITSTATUS (status) == 0)
    landing_tree = got > 0;
}

/* Print the landing line: once, from whichever exit path reaches it
   first — just before the one-shot exit summary, at a one-shot budget
   stop, or at the interactive final prompt. */
void
run_landing_report (void)
{
  const char *tree_text;
  char subject_text[LANDING_SUBJECT_MAX + 16];
  char tag_text[16];
  char push_text[16];

  if (landing_reported)
    return;
  landing_reported = 1;
  landing_probe_tree ();
  if (landing_subject[0] != 0)
    snprintf (subject_text, sizeof (subject_text), " (last: %s)", landing_subject);
  else
    subject_text[0] = 0;
  if (landing_tags == 0)
    snprintf (tag_text, sizeof (tag_text), "none");
  else
    snprintf (tag_text, sizeof (tag_text), "%d", landing_tags);
  if (landing_pushes == 0)
    snprintf (push_text, sizeof (push_text), "none");
  else
    snprintf (push_text, sizeof (push_text), "%d", landing_pushes);
  tree_text = landing_tree < 0 ? "" : (landing_tree ? ", worktree dirty" : ", worktree clean");
  /* The interactive prompt is an open typing row — the editor draws it
     without a trailing newline so the answer types on that row — and a
     Ctrl-C or EOF at the prompt exits with the cursor still sitting on
     it. The report must start on its own row, not glue onto the
     abandoned prompt; the break is a no-op when the row already ended. */
  print_line_break ();
  print_formatted ("[landing] %d commits%s, tag %s, push %s%s\n",
                   landing_commits, subject_text, tag_text, push_text, tree_text);
}
