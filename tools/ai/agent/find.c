/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The find side of the search pair plus the machinery both searches
   share: the .gitignore engine, the sorted directory walker with its
   budgets, the external-engine process plumbing (fork, exec, and the
   row pump), the fd-driven finder with its silent fall back to the
   in-process walk, and the `ai find` command-line form. grep.c builds
   its content search on this module through find.h. The module
   depends only on libc; the one optional host dependency is the
   external engine — AI_SEARCH_ENGINE=external forks and execs the
   installed fd directly, never a shell, and falls back to the
   in-process walk on any trouble. */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "find.h"

/* The ignore engine's own bounds: how many patterns one repository
   chain may hold and how long one .gitignore line may be, both parsed
   in this module. The engine's contract and types are in find.h. */
#define MAX_IGNORE_PATTERNS 4096
#define MAX_IGNORE_LINE 1024

void
ignore_release (IgnoreState *ignore)
{
  size_t index;

  for (index = 0; index < ignore->count; index++)
    free (ignore->items[index].text);
  free (ignore->items);
  free (ignore->marks);
  ignore->items = NULL;
  ignore->marks = NULL;
  ignore->count = 0;
  ignore->slots = 0;
  ignore->levels = 0;
  ignore->mark_slots = 0;
}

void
ignore_pop (IgnoreState *ignore)
{
  size_t index;

  if (ignore->levels == 0)
    return;
  for (index = ignore->marks[ignore->levels - 1]; index < ignore->count; index++)
    free (ignore->items[index].text);
  ignore->count = ignore->marks[--ignore->levels];
}

/* Push one directory's .gitignore as a level. Every directory gets a
   level whether or not it holds a file, so pushes and pops stay paired
   without call-site bookkeeping. Parse failures just stop the level
   short: fewer patterns means more visible entries, the safe side. */
void
ignore_push_level (IgnoreState *ignore, const char *directory)
{
  char path[PATH_MAX];
  FILE *file;
  char *line = NULL;
  size_t capacity = 0;
  ssize_t length;
  size_t base_length = strlen (directory);

  if (ignore->levels == ignore->mark_slots)
    {
      size_t *grown;
      size_t slots = ignore->mark_slots != 0 ? ignore->mark_slots * 2 : 16;

      grown = realloc (ignore->marks, slots * sizeof (*grown));
      if (grown == NULL)
        return;
      ignore->marks = grown;
      ignore->mark_slots = slots;
    }
  ignore->marks[ignore->levels++] = ignore->count;
  if (snprintf (path, sizeof (path), "%s/.gitignore", directory) >= (int)sizeof (path))
    return;
  file = fopen (path, "r");
  if (file == NULL)
    return;
  while ((length = getline (&line, &capacity, file)) >= 0)
    {
      /* line stays getline's handle (a moved pointer would corrupt the
         next read), so the parse walks a separate cursor. */
      const char *cursor;
      IgnorePattern pattern;

      while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r' || line[length - 1] == ' '))
        length--;
      if (length >= MAX_IGNORE_LINE)
        continue;
      line[length] = 0;
      if (length == 0 || line[0] == '#' || ignore->count >= MAX_IGNORE_PATTERNS)
        continue;
      memset (&pattern, 0, sizeof (pattern));
      cursor = line;
      if (cursor[0] == '!')
        {
          pattern.negate = 1;
          cursor++;
          length--;
        }
      if (length > 0 && cursor[length - 1] == '/')
        {
          pattern.dir_only = 1;
          length--;
        }
      pattern.anchored = memchr (cursor, '/', (size_t)length) != NULL;
      if (pattern.anchored && cursor[0] == '/')
        {
          cursor++;
          length--;
        }
      /* A leading star-star-slash wants the pattern at any depth; with
         a single component left that is just the basename form, and
         with more slashes it stays top-level-anchored, a miss on the
         noisy side. */
      if (length > 2 && strncmp (cursor, "**/", 3) == 0)
        {
          cursor += 3;
          length -= 3;
          if (memchr (cursor, '/', (size_t)length) == NULL)
            pattern.anchored = 0;
        }
      /* A trailing slash-star-star wants everything under a directory;
         pruning the directory itself is the same deal in practice. */
      if (pattern.anchored && length > 2 && strncmp (cursor + length - 3, "/**", 3) == 0)
        {
          length -= 3;
          pattern.dir_only = 1;
        }
      if (length == 0)
        continue;
      pattern.text = malloc ((size_t)length + 1);
      if (pattern.text == NULL)
        break;
      memcpy (pattern.text, cursor, (size_t)length);
      pattern.text[length] = 0;
      pattern.base_length = base_length;
      if (ignore->count == ignore->slots)
        {
          IgnorePattern *grown;
          size_t slots = ignore->slots != 0 ? ignore->slots * 2 : 16;

          grown = realloc (ignore->items, slots * sizeof (*grown));
          if (grown == NULL)
            {
              free (pattern.text);
              break;
            }
          ignore->items = grown;
          ignore->slots = slots;
        }
      ignore->items[ignore->count++] = pattern;
    }
  free (line);
  fclose (file);
}

/* The ignore verdict for one child: every level from the repository
   root down to the current directory gets a say, in file order, and
   the last matching pattern wins — the precedence git gives deeper
   files and later lines. */
int
ignore_matches (const IgnoreState *ignore, const char *child_absolute, const char *name, int is_dir)
{
  int ignored = 0;
  size_t level;
  size_t index;

  for (level = 0; level < ignore->levels; level++)
    {
      size_t end = level + 1 < ignore->levels ? ignore->marks[level + 1] : ignore->count;

      for (index = ignore->marks[level]; index < end; index++)
        {
          const IgnorePattern *pattern = &ignore->items[index];

          if (pattern->dir_only && !is_dir)
            continue;
          if (pattern->anchored)
            {
              const char *relative = child_absolute + pattern->base_length;

              if (*relative == '/')
                relative++;
              if (*relative != 0 && fnmatch (pattern->text, relative, FNM_PATHNAME) == 0)
                ignored = !pattern->negate;
            }
          else if (fnmatch (pattern->text, name, 0) == 0)
            ignored = !pattern->negate;
        }
    }
  return ignored;
}

/* Load the .gitignore chain for a walk root: the nearest enclosing git
   repository tops the stack, then every directory from it down to the
   search root contributes a level, so a search rooted below the
   repository still sees the repository's rules. Returns 0 with nothing
   pushed when no repository encloses the root — rg's rule that ignore
   files only count inside a repo. The walk root itself is never
   filtered: the model named it explicitly. */
int
ignore_push_chain (IgnoreState *ignore, const char *absolute)
{
  size_t chain[MAX_WALK_DEPTH + 2];
  size_t depth_count = 0;
  size_t length = strlen (absolute);
  size_t index;
  char probe[PATH_MAX];

  while (depth_count < sizeof (chain) / sizeof (chain[0]))
    {
      char git_path[PATH_MAX + 8];

      chain[depth_count++] = length;
      if (snprintf (git_path, sizeof (git_path), "%.*s/.git", (int)length, absolute) < (int)sizeof (git_path)
          && access (git_path, F_OK) == 0)
        break;
      if (length == 0)
        return 0;
      while (length > 0 && absolute[length - 1] != '/')
        length--;
      while (length > 0 && absolute[length - 1] == '/')
        length--;
    }
  if (depth_count == sizeof (chain) / sizeof (chain[0]))
    return 0;
  for (index = depth_count; index > 0; index--)
    {
      snprintf (probe, sizeof (probe), "%.*s", (int)chain[index - 1], absolute);
      ignore_push_level (ignore, probe);
    }
  return 1;
}

/* --- The optional external engines: rg and fd --------------------------- */

/* AI_SEARCH_ENGINE=external hands the search pair to host rg and fd
   when they are installed, buying native speed on the machines that
   have them. The switch rides the same layers as every other setting
   — the environment per invocation, then ~/.ai/settings.json, then
   the default — and unset or any other value keeps the built-in
   walker, so the static binary searches any host with no
   dependencies. Either way the model sees one interface: no
   approval, the same row formats, the same caps, and any trouble —
   missing binary, launch failure, timeout, unhappy exit — quietly
   falls back to the built-in walker, so nothing about the engine ever
   reaches the conversation. No shell is involved: the tools fork and
   exec the resolved binary directly with a closed argv, which keeps
   the promise --no-shell makes, and the child never gets Landlock
   because the engines only read the tree the resolver already
   confined, exactly like the in-process walker. */
static int search_timeout = 600;

void
tool_set_search_timeout (int seconds)
{
  search_timeout = seconds;
}

time_t
search_deadline (void)
{
  return search_timeout > 0 ? time (NULL) + search_timeout : 0;
}

/* The external-engine switch, read through config_value so the
   environment outranks ~/.ai/settings.json exactly like every other
   setting; unset or any other value keeps the built-in walker. */
int
search_engine_external (void)
{
  const char *setting = config_value ("AI_SEARCH_ENGINE");

  return setting != NULL && strcmp (setting, "external") == 0;
}

/* One program name resolved through PATH: the absolute path lands in
   resolved, and a missing or non-executable name returns 0. */
int
locate_program (const char *name, char *resolved, size_t capacity)
{
  const char *scan = getenv ("PATH");

  if (scan == NULL)
    return 0;
  while (*scan != 0)
    {
      const char *end = strchr (scan, ':');
      size_t length = end != NULL ? (size_t) (end - scan) : strlen (scan);

      if (length > 0)
        {
          int used = snprintf (resolved, capacity, "%.*s/%s", (int) length, scan, name);

          if (used > 0 && (size_t) used < capacity && access (resolved, X_OK) == 0)
            return 1;
        }
      scan += length;
      if (*scan == ':')
        scan++;
    }
  return 0;
}

/* The forked child for one external search: default dispositions, a
   quiet stdin and stderr, stdout on the pipe, the search root as its
   working directory, then the engine itself. Never returns. */
static void
spawn_search_child (int pipe_fds[2], char *const argv[], const char *directory)
{
  struct sigaction action;
  int null;

  /* The parent may ignore SIGPIPE; the engine should die naturally
     when the capture stops reading instead of running on. */
  memset (&action, 0, sizeof (action));
  action.sa_handler = SIG_DFL;
  sigaction (SIGPIPE, &action, NULL);
  close (pipe_fds[0]);
  dup2 (pipe_fds[1], STDOUT_FILENO);
  null = open ("/dev/null", O_RDWR);
  if (null >= 0)
    {
      dup2 (null, STDIN_FILENO);
      dup2 (null, STDERR_FILENO);
      if (null > STDERR_FILENO)
        close (null);
    }
  if (pipe_fds[1] != STDOUT_FILENO)
    close (pipe_fds[1]);
  if (chdir (directory) < 0)
    _exit (126);
  execv (argv[0], argv);
  _exit (127);
}

/* Run one external search to completion, handing every whole output
   row to the sink without its newline. Returns 0 when the program
   exited on its own, 1 when the sink asked to stop early (the capture
   cap), and -1 when the run went wrong — launch failure, timeout, or
   a signal death — which sends the caller back to the built-in
   walker. A row longer than the buffer cannot become a whole line
   under the cap anyway; it is skipped and reported through
   row_overflow so the caller can mark the result truncated. */
int
run_search_program (char *const argv[], const char *directory, time_t deadline,
                    SearchRowSink sink, void *context, int *row_overflow, int *exit_status)
{
  static char row[TOOL_OUTPUT_SIZE + 1];
  int pipe_fds[2];
  pid_t child;
  size_t row_length = 0;
  int dropped_row = 0;
  int status = 0;
  struct pollfd descriptor;

  *exit_status = 0;
  *row_overflow = 0;
  if (pipe2 (pipe_fds, O_CLOEXEC) < 0)
    return -1;
  /* The child's dup2'd stdout clears the close-on-exec flag, so the
     write end stays open across the exec; only the parent's read end
     polls, non-blocking, so a full pipe backpressures the engine. */
  if (fcntl (pipe_fds[0], F_SETFL, O_NONBLOCK) < 0)
    {
      close (pipe_fds[0]);
      close (pipe_fds[1]);
      return -1;
    }
  child = fork ();
  if (child < 0)
    {
      close (pipe_fds[0]);
      close (pipe_fds[1]);
      return -1;
    }
  if (child == 0)
    spawn_search_child (pipe_fds, argv, directory);
  close (pipe_fds[1]);
  descriptor.fd = pipe_fds[0];
  descriptor.events = POLLIN;
  for (;;)
    {
      char chunk[2048];
      ssize_t received;
      int poll_result;

      poll_result = poll (&descriptor, 1, 100);
      if (poll_result < 0)
        {
          if (errno == EINTR)
            continue;
          break;
        }
      if (poll_result > 0 && (descriptor.revents & (POLLIN | POLLHUP)))
        {
          received = read (pipe_fds[0], chunk, sizeof (chunk));
          if (received > 0)
            {
              size_t start = 0;

              while (start < (size_t) received)
                {
                  const char *newline = memchr (chunk + start, '\n', (size_t) received - start);
                  size_t piece = newline != NULL
                                     ? (size_t) (newline - (chunk + start)) + 1
                                     : (size_t) received - start;

                  if (dropped_row)
                    ;
                  else if (row_length + piece > sizeof (row))
                    {
                      dropped_row = 1;
                      *row_overflow = 1;
                    }
                  else
                    {
                      memcpy (row + row_length, chunk + start, piece);
                      row_length += piece;
                    }
                  if (newline != NULL)
                    {
                      if (!dropped_row && sink (row, row_length - 1, context) != 0)
                        {
                          close (pipe_fds[0]);
                          kill (child, SIGKILL);
                          while (waitpid (child, &status, 0) < 0 && errno == EINTR)
                            ;
                          return 1;
                        }
                      row_length = 0;
                      dropped_row = 0;
                    }
                  start += piece;
                }
            }
          else if (received == 0)
            break;
          else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            break;
        }
      if (deadline > 0 && time (NULL) >= deadline)
        {
          close (pipe_fds[0]);
          kill (child, SIGKILL);
          while (waitpid (child, &status, 0) < 0 && errno == EINTR)
            ;
          return -1;
        }
    }
  close (pipe_fds[0]);
  while (waitpid (child, &status, 0) < 0 && errno == EINTR)
    ;
  if (WIFEXITED (status))
    {
      *exit_status = WEXITSTATUS (status);
      return 0;
    }
  return -1;
}

/* Names worth visiting in one directory, sorted so two runs of the same
   search agree: dot entries, anything hidden, and .git (already hidden,
   but named for the reader) stay out. Returns a malloc'd array of
   malloc'd names with *COUNT set, or NULL with *COUNT 0 when the
   directory cannot be read. The caller frees every name and the array. */
char **
sorted_walk_entries (const char *directory, size_t *count)
{
  char **names = NULL;
  size_t held = 0;
  size_t slots = 16;
  size_t index;
  DIR *handle = opendir (directory);
  struct dirent *entry;

  *count = 0;
  if (handle == NULL)
    return NULL;
  names = malloc (slots * sizeof (*names));
  while (names != NULL && (entry = readdir (handle)) != NULL)
    {
      char **grown;

      if (entry->d_name[0] == '.')
        continue;
      if (held == slots)
        {
          slots *= 4;
          grown = realloc (names, slots * sizeof (*names));
          if (grown == NULL)
            break;
          names = grown;
        }
      names[held] = malloc (strlen (entry->d_name) + 1);
      if (names[held] == NULL)
        break;
      strcpy (names[held], entry->d_name);
      held++;
    }
  closedir (handle);
  if (names == NULL)
    return NULL;
  for (index = 0; index + 1 < held; index++)
    {
      size_t swap;

      for (swap = index + 1; swap < held; swap++)
        if (strcmp (names[swap], names[index]) < 0)
          {
            char *moved = names[index];

            names[index] = names[swap];
            names[swap] = moved;
          }
    }
  *count = held;
  return names;
}

void
free_walk_entries (char **names, size_t count)
{
  size_t index;

  for (index = 0; index < count; index++)
    free (names[index]);
  free (names);
}

/* One line of search output. Returns 0 when it fit, -1 when the output
   window is full (the walk marks itself truncated and stops). */
int
walk_append (WalkState *state, char *output, const char *text, size_t length)
{
  if (state->captured + length + 1 > TOOL_OUTPUT_SIZE)
    {
      state->truncated = 1;
      return -1;
    }
  memcpy (output + state->captured, text, length);
  state->captured += length;
  output[state->captured] = 0;
  return 0;
}

typedef struct
{
  char *output;
  size_t capacity;
  size_t captured;
  int truncated;
  const char *glob;
  size_t found;
} FindSink;

/* The find sink: fd lists candidates with a "./" prefix and
   directories with a trailing slash. The glob filters here, against
   the same relative path the built-in walker matches, so both engines
   agree on what "*" and "?" cross — fd's own pattern dialect matches
   basenames unless the pattern carries a slash, which is not this
   tool's contract. */
static int
find_row (const char *line, size_t length, void *context)
{
  FindSink *sink = context;
  char path[PATH_MAX];
  size_t directory = 0;

  if (length >= 2 && line[0] == '.' && line[1] == '/')
    {
      line += 2;
      length -= 2;
    }
  if (length > 0 && line[length - 1] == '/')
    {
      directory = 1;
      length--;
    }
  if (length >= sizeof (path))
    return 0;
  memcpy (path, line, length);
  path[length] = 0;
  if (sink->glob[0] != 0 && fnmatch (sink->glob, path, 0) != 0)
    return 0;
  if (sink->captured + length + 2 > sink->capacity)
    {
      sink->truncated = 1;
      return 1;
    }
  memcpy (sink->output + sink->captured, path, length);
  sink->captured += length;
  if (directory)
    sink->output[sink->captured++] = '/';
  sink->output[sink->captured++] = '\n';
  sink->found++;
  return 0;
}

/* One find_files through host fd (fdfind on the distributions that
   spell it that way). Zero: the result stands. -1: the built-in walker
   should answer instead. */
static int
external_find (const char *root, const char *path, const char *glob, int type_filter, char *output,
               ToolResult *result)
{
  char program[PATH_MAX];
  char *argv[10];
  size_t index = 0;
  FindSink sink;
  time_t deadline = search_deadline ();
  int exit_status = 0;
  int row_overflow = 0;
  char note[96];
  int run;

  if (!locate_program ("fd", program, sizeof (program))
      && !locate_program ("fdfind", program, sizeof (program)))
    return -1;
  /* An empty pattern lists every candidate — hidden entries, symlinks,
     and .gitignore rules handled fd's way, which matches the walker —
     and the glob filters in the sink. Repeated "-t" flags union the
     types, so the unfiltered call still keeps special entries out the
     way the built-in walker does. */
  argv[index++] = program;
  argv[index++] = "-s";
  if (type_filter == 1)
    {
      argv[index++] = "-t";
      argv[index++] = "f";
    }
  else if (type_filter == 2)
    {
      argv[index++] = "-t";
      argv[index++] = "d";
    }
  else
    {
      argv[index++] = "-t";
      argv[index++] = "f";
      argv[index++] = "-t";
      argv[index++] = "d";
    }
  argv[index++] = (char *) "";
  argv[index++] = (char *) ".";
  argv[index] = NULL;
  sink.output = output;
  sink.capacity = TOOL_OUTPUT_SIZE;
  sink.captured = 0;
  sink.truncated = 0;
  sink.glob = glob;
  sink.found = 0;
  run = run_search_program (argv, root, deadline, find_row, &sink, &row_overflow, &exit_status);
  if (run < 0)
    return -1;
  /* Zero is a completed run and one is the capture cap stopping the
     stream; fd exits 0 even with nothing found. */
  if (run == 0 && exit_status != 0)
    return -1;
  result->body = output;
  result->body_length = sink.captured;
  result->failed = 0;
  note[0] = 0;
  if (sink.truncated || row_overflow)
    snprintf (note, sizeof (note), "; output truncated - narrow the path or glob");
  snprintf (result->status, sizeof (result->status), "[find: %s, %zu path%s%s]", path, sink.found,
            sink.found == 1 ? "" : "s", note);
  return 0;
}

/* Depth-first walk with the find_files matcher. The glob is matched
   against the path relative to the search root with fnmatch's default
   star crossing directories, so a bare star glob reaches nested files
   while a "src/"-prefixed glob stays scoped. A matched directory is
   listed (trailing slash) and still descended: its children may match
   too. The walk root itself is never listed - fd and find start inside
   it, and "." would be noise. */
static void
walk_find (const char *absolute, const char *relative, int depth, const char *glob, int type_filter,
           WalkState *state, char *output)
{
  char **names;
  size_t count = 0;
  size_t index;
  struct stat info;

  if (lstat (absolute, &info) != 0)
    return;
  if (S_ISLNK (info.st_mode))
    return;
  if (!S_ISDIR (info.st_mode))
    {
      if (S_ISREG (info.st_mode) && (type_filter == 0 || type_filter == 1)
          && (glob[0] == 0 || fnmatch (glob, relative, 0) == 0))
        {
          char rendered[PATH_MAX + 8];
          int used = snprintf (rendered, sizeof (rendered), "%s\n", relative);

          if (used > 0 && (size_t)used < sizeof (rendered)
              && walk_append (state, output, rendered, (size_t)used) == 0)
            state->found_files++;
          else
            state->truncated = 1;
        }
      return;
    }
  if (relative[0] != 0 && (type_filter == 0 || type_filter == 2)
      && (glob[0] == 0 || fnmatch (glob, relative, 0) == 0))
    {
      char rendered[PATH_MAX + 8];
      int used = snprintf (rendered, sizeof (rendered), "%s/\n", relative);

      if (used > 0 && (size_t)used < sizeof (rendered)
          && walk_append (state, output, rendered, (size_t)used) == 0)
        state->found_dirs++;
      else
        state->truncated = 1;
    }
  if (depth >= MAX_WALK_DEPTH)
    {
      state->truncated = 1;
      return;
    }
  /* The same ignore rules as walk_grep: the root loads the repository
     chain, a child pushes its own file, ignored entries are neither
     listed nor descended. */
  if (depth == 0)
    state->ignore_active = ignore_push_chain (&state->ignore, absolute);
  else if (state->ignore_active)
    ignore_push_level (&state->ignore, absolute);
  names = sorted_walk_entries (absolute, &count);
  if (names != NULL)
    {
      for (index = 0; index < count; index++)
        {
          char child_absolute[PATH_MAX];
          char child_relative[PATH_MAX];
          struct stat child_info;

          state->entries++;
          if (state->entries > MAX_WALK_ENTRIES || state->truncated)
            {
              state->truncated = 1;
              break;
            }
          if (snprintf (child_absolute, sizeof (child_absolute), "%s/%s", absolute, names[index])
              >= (int)sizeof (child_absolute))
            continue;
          if (relative[0] != 0)
            {
              if (snprintf (child_relative, sizeof (child_relative), "%s/%s", relative, names[index])
                  >= (int)sizeof (child_relative))
                continue;
            }
          else if (snprintf (child_relative, sizeof (child_relative), "%s", names[index])
                   >= (int)sizeof (child_relative))
            continue;
          if (lstat (child_absolute, &child_info) != 0)
            continue;
          if (state->ignore_active
              && ignore_matches (&state->ignore, child_absolute, names[index], S_ISDIR (child_info.st_mode)))
            continue;
          walk_find (child_absolute, child_relative, depth + 1, glob, type_filter, state, output);
        }
      free_walk_entries (names, count);
    }
  if (depth > 0 && state->ignore_active)
    ignore_pop (&state->ignore);
}

int
tool_find_files (const char *root, const char *path, const char *glob, int type_filter, ToolResult *result)
{
  static char output[TOOL_OUTPUT_SIZE + 1];
  char resolved[PATH_MAX];
  char relative[PATH_MAX];
  WalkState state;

  memset (&state, 0, sizeof (state));
  result->body = output;
  result->body_length = 0;
  result->failed = 0;
  output[0] = 0;
  if (tool_confine_path (root, path, resolved, sizeof (resolved)) < 0)
    {
      tool_confine_refusal (path, root, result->status, sizeof (result->status));
      result->failed = 1;
      return 0;
    }
  /* Same deal as grep: the external finder takes directory sweeps,
     and anything it cannot do comes back to this walker. */
  {
    struct stat info;

    if (search_engine_external () && stat (resolved, &info) == 0 && S_ISDIR (info.st_mode)
        && external_find (resolved, path, glob, type_filter, output, result) == 0)
      return 0;
  }
  if (strcmp (path, ".") == 0)
    relative[0] = 0;
  else
    snprintf (relative, sizeof (relative), "%s", path);
  walk_find (resolved, relative, 0, glob, type_filter, &state, output);
  result->body_length = state.captured;
  snprintf (result->status, sizeof (result->status),
            "[find: %s, %zu path%s%s]", path, state.found_files + state.found_dirs,
            state.found_files + state.found_dirs == 1 ? "" : "s",
            state.truncated ? "; output truncated - narrow the path or glob" : "");
  ignore_release (&state.ignore);
  return 0;
}

/* The `ai find` command line: the tool's engine as a standalone
   command, rows on stdout. The exit status is find's own contract:
   0 whether or not anything matched, 1 an error, 2 a usage error. */
static void
find_usage (FILE *stream)
{
  fprintf (stream,
           "Usage: ai find [-t TYPE] GLOB [PATH]\n"
           "\n"
           "List paths whose path relative to PATH (default \".\") matches GLOB, an\n"
           "fnmatch glob in which a bare * crosses directories; matched directories\n"
           "list with a trailing slash and are still descended. Hidden entries and\n"
           "symlinks are skipped, and .gitignore rules apply inside a git repository;\n"
           "output is capped like the tool's, with the truncation note on stderr.\n"
           "\n"
           "  -t TYPE     list only files, or only directories\n"
           "  -h, --help  show this help\n"
           "\n"
           "With AI_SEARCH_ENGINE=external host fd answers instead, falling back to\n"
           "the built-in walker on any trouble. The switch reads the environment and\n"
           "~/.ai/settings.json, the environment winning.\n");
}

int
find_main (int argc, char **argv)
{
  ToolResult result;
  const char *glob = NULL;
  const char *search = ".";
  char absolute[PATH_MAX];
  char root[PATH_MAX];
  char entry[PATH_MAX];
  struct stat info;
  int type_filter = 0;
  int index = 1;

  while (index < argc && argv[index][0] == '-' && argv[index][1] != 0)
    {
      const char *option = argv[index];

      if (strcmp (option, "--") == 0)
        {
          index++;
          break;
        }
      if (strcmp (option, "-h") == 0 || strcmp (option, "--help") == 0)
        {
          find_usage (stdout);
          return 0;
        }
      if (strcmp (option, "-t") == 0 && index + 1 < argc)
        {
          const char *kind = argv[++index];

          if (strcmp (kind, "file") == 0)
            type_filter = 1;
          else if (strcmp (kind, "dir") == 0)
            type_filter = 2;
          else
            {
              find_usage (stderr);
              return 2;
            }
        }
      else
        {
          find_usage (stderr);
          return 2;
        }
      index++;
    }
  if (index >= argc)
    {
      find_usage (stderr);
      return 2;
    }
  glob = argv[index++];
  if (index < argc)
    search = argv[index++];
  if (index < argc)
    {
      find_usage (stderr);
      return 2;
    }
  /* The same settings layers every other surface reads: the env object
     may name AI_SEARCH_ENGINE, and a malformed ~/.ai/settings.json is
     a hard error, not a silent built-in walk. */
  if (config_load () < 0)
    return 1;
  if (realpath (search, absolute) == NULL || stat (absolute, &info) != 0)
    {
      fprintf (stderr, "ai find: cannot search %s: %s\n", search, strerror (errno));
      return 1;
    }
  if (S_ISDIR (info.st_mode))
    {
      snprintf (root, sizeof (root), "%s", absolute);
      snprintf (entry, sizeof (entry), ".");
    }
  else
    {
      /* A single file: the parent is the root and the name is the
         path, so the row carries the file's own name. */
      size_t split = strlen (absolute);

      while (split > 0 && absolute[split - 1] != '/')
        split--;
      snprintf (root, sizeof (root), "%.*s", (int)(split > 1 ? split - 1 : 1), absolute);
      snprintf (entry, sizeof (entry), "%s", absolute + split);
    }
  if (tool_find_files (root, entry, glob, type_filter, &result) < 0 || result.failed)
    {
      fprintf (stderr, "ai find: %s\n", result.status);
      return 1;
    }
  fwrite (result.body, 1, result.body_length, stdout);
  if (strstr (result.status, "truncated") != NULL)
    fprintf (stderr, "ai find: %s\n", result.status);
  return 0;
}
