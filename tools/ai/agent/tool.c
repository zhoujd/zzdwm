/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Built-in file tools: read_file, list_dir, grep, find_files,
   search_replace, and write_file. They take validated paths instead of
   shell lines, so workspace enforcement is containment
   (tool_confine_path) rather than lexical scanning of command text —
   variable expansion, command substitution, and encoded payloads never
   reach a shell through them. The module itself depends only on libc:
   results come back through ToolResult and the caller owns the
   approval boundary and the conversation. The one optional host
   dependency is the search engines — with AI_SEARCH_ENGINE=external,
   grep and find_files fork and exec the installed rg and fd directly,
   never a shell, and fall back to the in-process walkers on any
   trouble. */

#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <poll.h>
#include <regex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "msg.h"
#include "tool.h"
#include "roots.h"

/* Lines longer than this are split and numbered as two lines; files with
   such lines are better patched through the terminal tool anyway. */
#define MAX_TOOL_LINE 65536

/* The undo engine's quiet flag: the engine runs its inverse patches
   through tool_apply_patch itself, and those runs must not write
   worklog entries or journal themselves. */
static int undo_quiet;

/* Forward declaration: the journal recorder is defined with the rest of
   the undo engine, right after tool_apply_patch; the apply success path
   calls it in place. */
static void journal_note (const char *patch, const char *touched, size_t hunks, const char *first);

/* Containment test shared by both resolution paths: `resolved` must be
   root itself or live under it. A root of "/" contains any absolute path. */
static int
path_under_root (const char *root, size_t root_length, const char *resolved)
{
  if (root_length == 1 && root[0] == '/')
    return 0;
  if (strncmp (resolved, root, root_length) != 0)
    return -1;
  return resolved[root_length] == 0 || resolved[root_length] == '/' ? 0 : -1;
}

/* Resolve `path` to an absolute canonical path against the launch root,
   symlinked or not: a relative path means the workspace (the process
   cwd) and an absolute one stands on its own. A missing tail — a new
   file, possibly in directory chains that do not exist yet — resolves
   its deepest existing ancestor and rejoins the plain-name remainder. */
static int
resolve_against_root (const char *root, const char *path, char *resolved, size_t capacity)
{
  char absolute[PATH_MAX];
  size_t end;
  size_t found = 0;

  if (path[0] == '/')
    {
      if (strlen (path) >= sizeof (absolute))
        return -1;
      strcpy (absolute, path);
    }
  else if (snprintf (absolute, sizeof (absolute), "%s/%s", root, path) >= (int)sizeof (absolute))
    return -1;
  if (realpath (absolute, resolved) != NULL)
    return 0;
  /* A trailing slash names a directory, never a missing file target. */
  if (absolute[strlen (absolute) - 1] == '/')
    return -1;
  /* Climb from the full path to the deepest existing ancestor. */
  end = strlen (absolute);
  while (end > 0)
    {
      char saved = absolute[end];

      absolute[end] = 0;
      if (realpath (absolute, resolved) != NULL)
        {
          found = end;
          absolute[end] = saved;
          break;
        }
      absolute[end] = saved;
      while (end > 0 && absolute[end - 1] != '/')
        end--;
      while (end > 0 && absolute[end - 1] == '/')
        end--;
    }
  if (found == 0)
    return -1;
  /* Rejoin the missing tail. Every component must be a plain name: a
     "." or ".." there would dodge the containment check the resolved
     ancestor just passed, and a symlink cannot hide in a component
     that does not exist. */
  {
    const char *tail = absolute + found;
    size_t resolved_length = strlen (resolved);

    while (*tail != 0)
      {
        const char *slash = strchr (tail, '/');
        size_t component_length = slash != NULL ? (size_t)(slash - tail) : strlen (tail);

        if (component_length == 0)
          {
            tail++;
            continue;
          }
        if ((component_length == 1 && tail[0] == '.')
            || (component_length == 2 && tail[0] == '.' && tail[1] == '.'))
          return -1;
        if (resolved_length + component_length + 2 > capacity)
          return -1;
        resolved[resolved_length++] = '/';
        memcpy (resolved + resolved_length, tail, component_length);
        resolved_length += component_length;
        resolved[resolved_length] = 0;
        tail = slash != NULL ? slash + 1 : tail + component_length;
      }
  }
  return 0;
}

/* The multi-root walk behind both public confines: the path resolves
   once against the launch root and the result must land inside the
   workspace root or one of the registered extra roots (/tmp
   read-write, ~/.ai/projects read-only, the operator grants) — a
   relative path is never re-joined against each extra root, which
   would grant a phantom /tmp/leak.txt for what the symlink walk had
   already chased out of the workspace. `need_write` skips the
   read-only roots, so reads reach every grant while writes reach only
   the read-write ones — transcript integrity under ~/.ai/projects is
   protected here, at the model's tool calls. */
static int
confine_any_root (const char *root, const char *path, char *resolved, size_t capacity, int need_write)
{
  int index;

  if (resolve_against_root (root, path, resolved, capacity) < 0)
    return -1;
  if (path_under_root (root, strlen (root), resolved) == 0)
    return 0;
  for (index = 0; index < roots_count (); index++)
    {
      const char *root_path = roots_path (index);

      if (need_write && !roots_read_write (index))
        continue;
      if (path_under_root (root_path, strlen (root_path), resolved) == 0)
        return 0;
    }
  return -1;
}

/* File tools take a validated path instead of a shell line, so scope
   enforcement is containment here: the target must resolve inside the
   workspace root or one of the registered extra roots, symlinked or
   not. This bound holds regardless of --full-access; the terminal tool
   stays the wider escape hatch with its own approval. */
int
tool_confine_path (const char *root, const char *path, char *resolved, size_t capacity)
{
  return confine_any_root (root, path, resolved, capacity, 0);
}

/* The write-path form: read_file and list_dir accept every root, while
   the search_replace hunk parser, the undo unlinks, and the patch
   preflight accept the read-write roots only. */
int
tool_confine_writable_path (const char *root, const char *path, char *resolved, size_t capacity)
{
  return confine_any_root (root, path, resolved, capacity, 1);
}

/* The refusal every confine failure reports: the granted roots with
   their modes ride along, because that clause is the only guidance
   which survives context compaction. */
static void
confine_refusal (const char *path, const char *root, char *status, size_t capacity)
{
  char granted[1024];

  roots_render_granted (granted, sizeof (granted), root);
  snprintf (status, capacity, "Error: %s resolves outside the workspace scope; %s.", path, granted);
}

int
tool_read_file (const char *root, const char *path, long offset, long limit, ToolResult *result)
{
  static char output[TOOL_OUTPUT_SIZE + 1];
  char resolved[PATH_MAX];
  char line[MAX_TOOL_LINE];
  FILE *file;
  size_t captured = 0;
  long number = 0;
  long returned = 0;
  long overflow_line = 0;
  int counting = 0;

  /* The status prints the offset as the first returned line, so a caller
     passing 0 or less must never surface as "lines 0-...". */
  if (offset < 1)
    offset = 1;

  result->body = output;
  result->body_length = 0;
  result->failed = 0;
  if (tool_confine_path (root, path, resolved, sizeof (resolved)) < 0)
    {
      /* Memory bodies and transcripts live under the read-only
         ~/.ai/projects root, so read_file reaches them through the
         registered-roots walk like any other grant. */
      confine_refusal (path, root, result->status, sizeof (result->status));
      result->failed = 1;
      return 0;
    }
  file = fopen (resolved, "rb");
  if (file == NULL)
    {
      snprintf (result->status, sizeof (result->status), "Error: cannot read %s: %s", path, strerror (errno));
      result->failed = 1;
      return 0;
    }
  while (fgets (line, sizeof (line), file) != NULL)
    {
      size_t length = strlen (line);
      char numbered[MAX_TOOL_LINE + 32];
      size_t used;

      number++;
      if (number < offset || counting)
        continue;
      while (length > 0 && line[length - 1] == '\n')
        length--;
      used = (size_t)snprintf (numbered, sizeof (numbered), "%ld\t%.*s\n", number, (int)length, line);
      if (used >= sizeof (numbered))
        used = sizeof (numbered) - 1;
      if (captured + used > sizeof (output) - 1)
        {
          /* The window ends on whole numbered lines: a line that would not
             fit is skipped, never clipped mid-text, so the status range
             names exactly where the model should continue with offset. */
          if (returned == 0)
            overflow_line = number;
          counting = 1;
          continue;
        }
      memcpy (output + captured, numbered, used);
      captured += used;
      returned++;
      /* Once the window is complete, keep scanning so the status can
         report the true line total instead of where the capture stopped. */
      if (limit > 0 && returned == limit)
        counting = 1;
    }
  fclose (file);
  output[captured] = 0;
  result->body_length = captured;
  /* A windowed reply names the line range it actually returned, whether
     the window came from offset, limit, or the output cap; only a file
     that fit whole in one reply keeps the plain count. */
  if (returned != 0 && (offset > 1 || limit > 0 || returned < number - offset + 1))
    snprintf (result->status, sizeof (result->status), "[file read: %s, lines %ld-%ld of %ld]", path, offset,
              offset + returned - 1, number);
  else if (overflow_line > 0)
    snprintf (result->status, sizeof (result->status),
              "[file read: %s, 0 of %ld lines: line %ld is longer than the output window]", path, number,
              overflow_line);
  else
    snprintf (result->status, sizeof (result->status), "[file read: %s, %ld line%s]", path, returned,
              returned == 1 ? "" : "s");
  return 0;
}

int
tool_list_dir (const char *root, const char *path, ToolResult *result)
{
  static char output[TOOL_OUTPUT_SIZE + 1];
  char resolved[PATH_MAX];
  char **names = NULL;
  size_t count = 0;
  size_t captured = 0;
  size_t index;
  DIR *directory;
  struct dirent *entry;

  result->body = output;
  result->body_length = 0;
  result->failed = 0;
  if (tool_confine_path (root, path, resolved, sizeof (resolved)) < 0)
    {
      confine_refusal (path, root, result->status, sizeof (result->status));
      result->failed = 1;
      return 0;
    }
  directory = opendir (resolved);
  if (directory == NULL)
    {
      snprintf (result->status, sizeof (result->status), "Error: cannot list %s: %s", path, strerror (errno));
      result->failed = 1;
      return 0;
    }
  names = malloc (TOOL_OUTPUT_SIZE * sizeof (*names));
  if (names == NULL)
    {
      closedir (directory);
      snprintf (result->status, sizeof (result->status), "Error: out of memory while listing %s.", path);
      result->failed = 1;
      return 0;
    }
  while ((entry = readdir (directory)) != NULL)
    {
      if (strcmp (entry->d_name, ".") == 0 || strcmp (entry->d_name, "..") == 0)
        continue;
      if (strlen (entry->d_name) >= TOOL_OUTPUT_SIZE || count == TOOL_OUTPUT_SIZE)
        break;
      names[count] = malloc (strlen (entry->d_name) + 1);
      if (names[count] == NULL)
        break;
      strcpy (names[count], entry->d_name);
      count++;
    }
  closedir (directory);
  /* Sort by name so two listings of the same directory agree. */
  for (index = 0; index < count; index++)
    {
      size_t swap;

      for (swap = index + 1; swap < count; swap++)
        if (strcmp (names[swap], names[index]) < 0)
          {
            char *held = names[index];

            names[index] = names[swap];
            names[swap] = held;
          }
    }
  for (index = 0; index < count; index++)
    {
      char combined[PATH_MAX];
      char formatted[TOOL_OUTPUT_SIZE + 64];
      size_t used;
      struct stat info;

      if (snprintf (combined, sizeof (combined), "%s/%s", resolved, names[index]) >= (int)sizeof (combined))
        continue;
      if (stat (combined, &info) == 0 && S_ISDIR (info.st_mode))
        used = (size_t)snprintf (formatted, sizeof (formatted), "dir  -  %s/\n", names[index]);
      else if (stat (combined, &info) == 0)
        used = (size_t)snprintf (formatted, sizeof (formatted), "file %lld %s\n", (long long)info.st_size,
                                 names[index]);
      else
        used = (size_t)snprintf (formatted, sizeof (formatted), "?    -  %s\n", names[index]);
      if (used >= sizeof (formatted))
        used = sizeof (formatted) - 1;
      if (captured + used > sizeof (output) - 1)
        used = sizeof (output) - 1 - captured;
      memcpy (output + captured, formatted, used);
      captured += used;
      if (captured == sizeof (output) - 1)
        break;
    }
  for (index = 0; index < count; index++)
    free (names[index]);
  free (names);
  output[captured] = 0;
  result->body_length = captured;
  snprintf (result->status, sizeof (result->status), "[dir listing: %s, %zu entr%s]", path, count,
            count == 1 ? "y" : "ies");
  return 0;
}

/* --- The read-only search pair: grep and find_files --------------------- */

/* The search walk never follows symlinks and never descends into hidden
   entries, so it stays inside the resolved root by construction and
   cannot loop. Two budgets bound it on huge trees: entries visited and
   output captured; either one tripping marks the result truncated so
   the status tells the model to narrow the search. The same state
   carries grep's tallies so the walkers stay parameter-lean. */
#define MAX_WALK_ENTRIES 20000
#define MAX_WALK_DEPTH 48

/* The .gitignore approximation rg and fd users expect: inside a git
   repository the walk skips ignored entries. Coverage is the honest
   subset — comments, blanks, "!" negation, trailing-slash dir-only
   patterns, anchoring (a slash inside the pattern names a path from the
   .gitignore's directory), basename-at-any-depth otherwise, last match
   wins with deeper files overriding shallower. Corner git syntax the
   matcher cannot express simply fails to match, so a miss always lands
   on the noisy side, where the model still sees the file, never on the
   silently-hidden side. ".git" is already excluded as a hidden entry;
   .git/info/exclude and the global excludes file are skipped on
   purpose, and outside a git repository no ignore rules apply at all. */
#define MAX_IGNORE_PATTERNS 4096
#define MAX_IGNORE_LINE 1024

typedef struct
{
  char *text;         /* body after "!", a trailing "/", and a leading "/" or star-star-slash come off */
  size_t base_length; /* strlen of the directory holding the .gitignore this came from */
  int negate;
  int dir_only;
  int anchored;       /* the pattern names a path, not just a basename */
} IgnorePattern;

typedef struct
{
  IgnorePattern *items;
  size_t count;
  size_t slots;
  size_t *marks; /* level starts: marks[level] .. next mark (or count) is one .gitignore file */
  size_t levels;
  size_t mark_slots;
} IgnoreState;

static void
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

static void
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
static void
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
static int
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
static int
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
   have them. The default — the variable unset or any other value —
   keeps the built-in walker, so the static binary searches any host
   with no dependencies. Either way the model sees one interface: no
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

static int
search_engine_external (void)
{
  const char *setting = getenv ("AI_SEARCH_ENGINE");

  return setting != NULL && strcmp (setting, "external") == 0;
}

/* One program name resolved through PATH: the absolute path lands in
   resolved, and a missing or non-executable name returns 0. */
static int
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

typedef int (*SearchRowSink) (const char *line, size_t length, void *context);

/* Run one external search to completion, handing every whole output
   row to the sink without its newline. Returns 0 when the program
   exited on its own, 1 when the sink asked to stop early (the capture
   cap), and -1 when the run went wrong — launch failure, timeout, or
   a signal death — which sends the caller back to the built-in
   walker. A row longer than the buffer cannot become a whole line
   under the cap anyway; it is skipped and reported through
   row_overflow so the caller can mark the result truncated. */
static int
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

typedef struct
{
  char *output;
  size_t capacity;
  size_t captured;
  int truncated;
} CaptureSink;

/* The body sink: whole rows append until the cap, then the read stops
   and the caller reports truncation. */
static int
capture_row (const char *line, size_t length, void *context)
{
  CaptureSink *sink = context;

  if (sink->captured + length + 1 > sink->capacity)
    {
      sink->truncated = 1;
      return 1;
    }
  memcpy (sink->output + sink->captured, line, length);
  sink->captured += length;
  sink->output[sink->captured++] = '\n';
  return 0;
}

typedef struct
{
  const char *glob;
  size_t count;
} CountSink;

/* The searched-file count sink: rg --files names the candidates the
   engine itself would open — ignore rules and hidden entries included
   — so counting the rows that pass the glob gives the "of M searched"
   tally. */
static int
count_row (const char *line, size_t length, void *context)
{
  CountSink *sink = context;
  char path[PATH_MAX];

  if (length >= 2 && line[0] == '.' && line[1] == '/')
    {
      line += 2;
      length -= 2;
    }
  if (sink->glob[0] != 0)
    {
      if (length >= sizeof (path))
        return 0;
      memcpy (path, line, length);
      path[length] = 0;
      if (fnmatch (sink->glob, path, 0) != 0)
        return 0;
    }
  sink->count++;
  return 0;
}

/* Split one "path:line:text" row by scanning from the right for the
   colon whose span to the next colon is a nonempty run of digits; the
   bytes before that colon are the file path. Zero means the row did
   not parse. */
static size_t
match_row_file_length (const char *line, size_t length)
{
  size_t position = length;

  while (position > 0)
    {
      size_t scan;
      size_t digits = 0;

      position--;
      if (line[position] != ':')
        continue;
      scan = position + 1;
      while (scan < length && line[scan] >= '0' && line[scan] <= '9')
        {
          digits++;
          scan++;
        }
      if (digits > 0 && scan < length && line[scan] == ':')
        return position;
    }
  return 0;
}

/* rg prefixes rows with "./" and its --glob flag would whitelist
   ignored files back into the walk (a glob outranks .gitignore), so
   the glob filter runs here on the captured rows: a row whose file
   fails it is dropped, the prefix comes off, and the tallies the
   status line reports survive the compaction in place. Single-threaded
   rg keeps each file's rows contiguous, so the file count is a
   change-detection count. */
static void
filter_grep_rows (char *output, size_t *captured, const char *glob, long *matches, size_t *files_matched)
{
  char previous[PATH_MAX];
  size_t previous_length = 0;
  size_t read = 0;
  size_t write = 0;

  *matches = 0;
  *files_matched = 0;
  while (read < *captured)
    {
      char *row = output + read;
      char *newline = memchr (row, '\n', *captured - read);
      size_t length = newline != NULL ? (size_t) (newline - row) + 1 : *captured - read;
      size_t body_length = length - (row[length - 1] == '\n' ? 1 : 0);
      size_t file_offset = 0;
      size_t file_length = match_row_file_length (row, body_length);
      int keep = 1;

      if (body_length >= 2 && row[0] == '.' && row[1] == '/')
        {
          file_offset = 2;
          if (file_length >= 2)
            file_length -= 2;
        }
      if (glob[0] != 0 && file_length > 0 && file_length < sizeof (previous))
        {
          char saved = row[file_offset + file_length];

          row[file_offset + file_length] = 0;
          keep = fnmatch (glob, row + file_offset, 0) == 0;
          row[file_offset + file_length] = saved;
        }
      if (keep)
        {
          const char *kept = row + file_offset;
          size_t kept_length = length - file_offset;

          if (write != (size_t) (kept - output))
            memmove (output + write, kept, kept_length);
          *matches += 1;
          if (file_length > 0
              && (file_length != previous_length || memcmp (output + write, previous, file_length) != 0))
            *files_matched += 1;
          if (file_length > 0 && file_length < sizeof (previous))
            {
              memcpy (previous, output + write, file_length);
              previous_length = file_length;
            }
          write += kept_length;
        }
      read += length;
    }
  *captured = write;
}

/* One grep through host rg. Zero: the result stands in result and
   output. -1: the built-in walker should answer instead. */
static int
external_grep (const char *root, const char *path, const char *pattern, const char *glob, int case_fold,
               char *output, ToolResult *result)
{
  char program[PATH_MAX];
  char *argv[16];
  size_t index = 0;
  CaptureSink capture;
  CountSink counter;
  time_t deadline = search_timeout > 0 ? time (NULL) + search_timeout : 0;
  int exit_status = 0;
  int row_overflow = 0;
  long matches = 0;
  size_t files_matched = 0;
  char note[96];
  int run;

  if (!locate_program ("rg", program, sizeof (program)))
    return -1;
  /* Numbered rows without per-file headings; engine chatter stays on
   the silenced stderr; one thread keeps a file's rows contiguous for
   the count; "--" protects a pattern that starts with a dash. */
  argv[index++] = program;
  argv[index++] = "-n";
  argv[index++] = "--no-heading";
  argv[index++] = "--color";
  argv[index++] = "never";
  argv[index++] = "--no-messages";
  argv[index++] = "-j";
  argv[index++] = "1";
  if (case_fold)
    argv[index++] = "-i";
  argv[index++] = "--";
  argv[index++] = (char *) pattern;
  argv[index++] = (char *) ".";
  argv[index] = NULL;
  capture.output = output;
  capture.capacity = TOOL_OUTPUT_SIZE;
  capture.captured = 0;
  capture.truncated = 0;
  run = run_search_program (argv, root, deadline, capture_row, &capture, &row_overflow, &exit_status);
  /* Zero is a completed run; one is the capture cap stopping the
     stream, whose partial body still stands. rg exits 1 for "no
     matches" and anything else is an error the built-in walker gets
     to judge for itself. */
  if (run < 0)
    return -1;
  if (run == 0 && exit_status != 0 && exit_status != 1)
    return -1;
  filter_grep_rows (output, &capture.captured, glob, &matches, &files_matched);
  /* The searched tally is a second, cheap pass: --files names the
     candidates without reading contents, under the same ignore and
     hidden rules. rg exits 1 when the candidate list is empty. */
  index = 0;
  argv[index++] = program;
  argv[index++] = "--files";
  argv[index++] = "--no-messages";
  argv[index] = NULL;
  counter.glob = glob;
  counter.count = 0;
  if (run_search_program (argv, root, deadline, count_row, &counter, &row_overflow, &exit_status) < 0
      || (exit_status != 0 && exit_status != 1))
    return -1;
  result->body = output;
  result->body_length = capture.captured;
  result->failed = 0;
  note[0] = 0;
  if (capture.truncated || row_overflow)
    snprintf (note, sizeof (note), "; output truncated - narrow the path or glob");
  snprintf (result->status, sizeof (result->status),
            "[grep: %s, %ld matching line(s) in %zu of %zu searched file(s)%s]", path, matches,
            files_matched, counter.count, note);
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
  time_t deadline = search_timeout > 0 ? time (NULL) + search_timeout : 0;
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

typedef struct
{
  size_t captured;
  size_t entries;
  int truncated;
  long matches;
  size_t files_matched;
  size_t searched;
  size_t binary_files;
  size_t found_files;
  size_t found_dirs;
  /* The gitignore approximation: the chain pushed at the walk root
     stays live until ignore_release, while child levels pop as the
     depth-first walk leaves each directory. */
  IgnoreState ignore;
  int ignore_active;
} WalkState;

/* Names worth visiting in one directory, sorted so two runs of the same
   search agree: dot entries, anything hidden, and .git (already hidden,
   but named for the reader) stay out. Returns a malloc'd array of
   malloc'd names with *COUNT set, or NULL with *COUNT 0 when the
   directory cannot be read. The caller frees every name and the array. */
static char **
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

static void
free_walk_entries (char **names, size_t count)
{
  size_t index;

  for (index = 0; index < count; index++)
    free (names[index]);
  free (names);
}

/* One line of search output. Returns 0 when it fit, -1 when the output
   window is full (the walk marks itself truncated and stops). */
static int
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

/* Grep one file. getline keeps NUL bytes visible (fgets would hide them
   behind strlen), so a binary file is detected and skipped whole rather
   than matched through its printable stretches; the return is 1 for a
   skipped binary file. Lines longer than MAX_TOOL_LINE are skipped
   unmatched: matching a truncated line could report a false hit or miss
   a real one past the cut. Matching lines print whole or not at all:
   one that would not fit the remaining window ends the capture with the
   truncation flag set. */
static int
grep_file (const char *absolute, const char *relative, regex_t *expression, WalkState *state, char *output)
{
  FILE *file = fopen (absolute, "r");
  char *line = NULL;
  size_t capacity = 0;
  ssize_t length;
  long number = 0;
  long before = state->matches;
  int binary = 0;

  if (file == NULL)
    return 0; /* unreadable entries are skipped, like rg's quiet ones */
  while ((length = getline (&line, &capacity, file)) >= 0)
    {
      size_t room;
      int used;

      number++;
      if (memchr (line, '\0', (size_t)length) != NULL)
        {
          binary = 1;
          break;
        }
      while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r'))
        length--;
      if (length >= (ssize_t) MAX_TOOL_LINE)
        continue;
      line[length] = 0;
      if (regexec (expression, line, 0, NULL, 0) != 0)
        continue;
      room = TOOL_OUTPUT_SIZE - state->captured;
      used = snprintf (output + state->captured, room + 1, "%s:%ld:%.*s\n", relative, number, (int)length,
                       line);
      if (used < 0)
        continue;
      if ((size_t)used > room)
        {
          state->truncated = 1;
          break;
        }
      state->captured += (size_t)used;
      state->matches++;
    }
  free (line);
  fclose (file);
  if (state->matches > before)
    state->files_matched++;
  return binary;
}

/* Depth-first walk with grep's matcher. A regular file as the root is
   searched directly, like rg on a named file; the glob filter applies
   to each file's path relative to the search root. */
static void
walk_grep (const char *absolute, const char *relative, int depth, regex_t *expression, const char *glob,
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
      if (S_ISREG (info.st_mode))
        {
          state->searched++;
          if (grep_file (absolute, relative, expression, state, output) != 0)
            state->binary_files++;
        }
      return;
    }
  if (depth >= MAX_WALK_DEPTH)
    {
      state->truncated = 1;
      return;
    }
  /* The walk root loads the repository's whole .gitignore chain, a
     child pushes just its own file, and ignored entries never descend
     (an ignored directory hides its subtree, like git pruning). */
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
          if (state->entries > MAX_WALK_ENTRIES)
            {
              state->truncated = 1;
              break;
            }
          if (state->truncated)
            break;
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
          if (S_ISLNK (child_info.st_mode))
            continue;
          if (state->ignore_active
              && ignore_matches (&state->ignore, child_absolute, names[index], S_ISDIR (child_info.st_mode)))
            continue;
          if (S_ISDIR (child_info.st_mode))
            walk_grep (child_absolute, child_relative, depth + 1, expression, glob, state, output);
          else if (S_ISREG (child_info.st_mode))
            {
              if (glob[0] != 0 && fnmatch (glob, child_relative, 0) != 0)
                continue;
              state->searched++;
              if (grep_file (child_absolute, child_relative, expression, state, output) != 0)
                state->binary_files++;
            }
        }
      free_walk_entries (names, count);
    }
  /* The root's chain lives until ignore_release; a child's own level
     pops before the walk returns to its parent. */
  if (depth > 0 && state->ignore_active)
    ignore_pop (&state->ignore);
}

int
tool_grep (const char *root, const char *path, const char *pattern, const char *glob, int case_fold,
           ToolResult *result)
{
  static char output[TOOL_OUTPUT_SIZE + 1];
  char resolved[PATH_MAX];
  char relative[PATH_MAX];
  regex_t expression;
  char compile_error[192];
  WalkState state;
  int compiled;

  memset (&state, 0, sizeof (state));
  result->body = output;
  result->body_length = 0;
  result->failed = 0;
  output[0] = 0;
  if (tool_confine_path (root, path, resolved, sizeof (resolved)) < 0)
    {
      confine_refusal (path, root, result->status, sizeof (result->status));
      result->failed = 1;
      return 0;
    }
  /* The external engine pays off on directory sweeps; a lone file
     stays with the in-process reader, and a directory sweep falls back
     to it on any engine trouble. */
  {
    struct stat info;

    if (search_engine_external () && stat (resolved, &info) == 0 && S_ISDIR (info.st_mode)
        && external_grep (resolved, path, pattern, glob, case_fold, output, result) == 0)
      return 0;
  }
  compiled = regcomp (&expression, pattern, REG_EXTENDED | REG_NOSUB | (case_fold ? REG_ICASE : 0));
  if (compiled != 0)
    {
      regerror (compiled, &expression, compile_error, sizeof (compile_error));
      regfree (&expression);
      snprintf (result->status, sizeof (result->status), "Error: invalid pattern: %s", compile_error);
      result->failed = 1;
      return 0;
    }
  /* The walk reports paths relative to the search root, so the root's
     own display name opens each line: "" for the workspace itself, the
     named path otherwise. */
  if (strcmp (path, ".") == 0)
    relative[0] = 0;
  else
    snprintf (relative, sizeof (relative), "%s", path);
  walk_grep (resolved, relative, 0, &expression, glob, &state, output);
  regfree (&expression);
  result->body_length = state.captured;
  {
    char note[96];

    note[0] = 0;
    if (state.truncated)
      snprintf (note, sizeof (note), "; output truncated - narrow the path or glob");
    if (state.binary_files != 0)
      snprintf (note + strlen (note), sizeof (note) - strlen (note), "; %zu binary file(s) skipped",
                state.binary_files);
    snprintf (result->status, sizeof (result->status),
              "[grep: %s, %ld matching line(s) in %zu of %zu searched file(s)%s]", path, state.matches,
              state.files_matched, state.searched, note);
  }
  ignore_release (&state.ignore);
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
      confine_refusal (path, root, result->status, sizeof (result->status));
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

int
tool_write_envelope (char *buffer, size_t capacity, const char *path, const char *content)
{
  static const char *const markers[] = {"<<<<<<< SEARCH", "=======", ">>>>>>> REPLACE"};
  size_t used;
  size_t index;

  /* A marker line inside the content would close the envelope early and
     hand the parser a mangled body; refuse those outright, the same way
     the patch parser refuses what it cannot read back. */
  for (index = 0; index < sizeof (markers) / sizeof (markers[0]); index++)
    {
      const char *cursor = content;
      size_t length = strlen (markers[index]);

      while ((cursor = strstr (cursor, markers[index])) != NULL)
        {
          const char *after = cursor + length;
          int whole_line = (cursor == content || cursor[-1] == '\n') && (*after == 0 || *after == '\n');

          if (whole_line)
            return 1;
          cursor = after;
        }
    }
  used = (size_t)snprintf (buffer, capacity, "%s\n<<<<<<< SEARCH\n=======\n%s\n>>>>>>> REPLACE\n", path,
                           content);
  return used < capacity ? 0 : -1;
}

/* Whole-line SEARCH/REPLACE matching. The block must start at a line
   beginning and end at a line boundary, and must be unique, so a patch can
   never land in the wrong place silently. A block may span several lines,
   so the needle has to fit the remaining content, not just the current
   line. */
static const char *
find_line_block (const char *content, const char *needle, size_t needle_length, int *occurrences)
{
  const char *content_end = content + strlen (content);
  const char *line = content;
  const char *found = NULL;

  *occurrences = 0;
  while (line < content_end)
    {
      const char *end = memchr (line, '\n', (size_t)(content_end - line));

      if ((size_t)(content_end - line) >= needle_length && memcmp (line, needle, needle_length) == 0
          && (line[needle_length] == '\n' || line[needle_length] == 0))
        {
          (*occurrences)++;
          found = line;
        }
      if (end == NULL)
        break;
      line = end + 1;
    }
  return found;
}

static long
count_lines (const char *text, size_t length)
{
  long lines = 0;
  size_t index;

  for (index = 0; index < length; index++)
    if (text[index] == '\n')
      lines++;
  if (length > 0 && text[length - 1] != '\n')
    lines++;
  return lines;
}

/* Diagnostic matching for a failed exact match: compare one line pair
   while ignoring blanks around the text on both sides. */
static int
line_matches_relaxed (const char *file_line, size_t file_length, const char *needle_line, size_t needle_length)
{
  size_t file_begin = 0;
  size_t file_end = file_length;
  size_t needle_begin = 0;
  size_t needle_end = needle_length;

  while (file_begin < file_end && (file_line[file_begin] == ' ' || file_line[file_begin] == '\t'))
    file_begin++;
  while (file_end > file_begin && (file_line[file_end - 1] == ' ' || file_line[file_end - 1] == '\t'))
    file_end--;
  while (needle_begin < needle_end && (needle_line[needle_begin] == ' ' || needle_line[needle_begin] == '\t'))
    needle_begin++;
  while (needle_end > needle_begin && (needle_line[needle_end - 1] == ' ' || needle_line[needle_end - 1] == '\t'))
    needle_end--;
  if (file_end - file_begin != needle_end - needle_begin)
    return 0;
  return memcmp (file_line + file_begin, needle_line + needle_begin, file_end - file_begin) == 0;
}

/* Diagnostic matching for a failed exact match: does the needle block
   line up with the file starting at `file_line`, a line beginning, once
   blanks around each line are ignored? The result only explains a miss,
   so it never has to be unique and is never applied. */
static int
block_matches_relaxed (const char *file_line, const char *content_end, const char *needle, size_t needle_length)
{
  const char *file_position = file_line;
  const char *needle_position = needle;
  const char *needle_end = needle + needle_length;

  while (needle_position < needle_end)
    {
      const char *needle_newline = memchr (needle_position, '\n', (size_t)(needle_end - needle_position));
      size_t needle_line_length = needle_newline != NULL ? (size_t)(needle_newline - needle_position)
                                                         : (size_t)(needle_end - needle_position);
      const char *file_newline = memchr (file_position, '\n', (size_t)(content_end - file_position));
      size_t file_line_length = file_newline != NULL ? (size_t)(file_newline - file_position)
                                                     : (size_t)(content_end - file_position);

      if (file_position >= content_end
          || !line_matches_relaxed (file_position, file_line_length, needle_position, needle_line_length))
        return 0;
      needle_position = needle_newline != NULL ? needle_newline + 1 : needle_end;
      file_position = file_newline != NULL ? file_newline + 1 : content_end;
    }
  return 1;
}

/* Diagnostic matching for a failed exact match: walk the file line by
   line and return the first place the needle block matches once blanks
   are ignored, with its 1-based line number for the error message. */
static const char *
find_line_block_relaxed (const char *content, const char *needle, size_t needle_length, int *line_number)
{
  const char *content_end = content + strlen (content);
  const char *line = content;
  const char *found = NULL;
  int number = 0;

  *line_number = 0;
  while (line < content_end)
    {
      const char *end = memchr (line, '\n', (size_t)(content_end - line));

      number++;
      if (found == NULL && block_matches_relaxed (line, content_end, needle, needle_length))
        {
          found = line;
          *line_number = number;
        }
      if (end == NULL)
        break;
      line = end + 1;
    }
  return found;
}

/* Render one line with its whitespace visible so the model can copy the
   exact bytes: a tab becomes \t, a carriage return \r, a backslash \\,
   other control bytes \xNN. Long lines are cut with "...". */
static void
escape_line (const char *line, size_t length, char *output, size_t capacity)
{
  static const char digits[] = "0123456789abcdef";
  size_t position = 0;
  size_t index;

  if (capacity == 0)
    return;
  /* Keep room for the "..." cut and the terminator behind the worst
     four-byte escape an iteration can emit. */
  for (index = 0; index < length && position + 8 < capacity; index++)
    {
      unsigned char byte = (unsigned char)line[index];

      if (byte == '\t' || byte == '\r' || byte == '\\')
        {
          output[position++] = '\\';
          output[position++] = byte == '\t' ? 't' : (byte == '\r' ? 'r' : '\\');
        }
      else if (byte < 32 || byte == 127)
        {
          output[position++] = '\\';
          output[position++] = 'x';
          output[position++] = digits[byte >> 4];
          output[position++] = digits[byte & 15];
        }
      else
        output[position++] = (char)byte;
    }
  if (index < length)
    {
      output[position++] = '.';
      output[position++] = '.';
      output[position++] = '.';
    }
  output[position] = 0;
}

/* Line ranges for the hunks of the patch being applied: where each
   hunk's lines sit in the file once the whole patch has applied, so the
   status line can point the agent straight back at them. Every later
   hunk shifts the ranges above which it changes the line count. deleted
   marks a hunk whose empty REPLACE body removed its lines outright.
   multi is set when the patch touched more than one file and overflow
   when the range table filled up; both only silence the status suffix,
   never the patch itself. */
typedef struct
{
  long first[MAX_HUNK_RANGES];
  long last[MAX_HUNK_RANGES];
  int deleted[MAX_HUNK_RANGES];
  size_t count;
  int multi;
  int overflow;
} HunkRanges;

/* The 1-based line number of the byte at offset: one more than the
   newlines that precede it. */
static long
line_number_at (const char *text, size_t offset)
{
  long line = 1;
  size_t index;

  for (index = 0; index < offset; index++)
    if (text[index] == '\n')
      line++;
  return line;
}

/* Record one applied hunk's lines, first through last as they stand in
   the content right now. */
static void
record_hunk_range (HunkRanges *ranges, long first, long last, int deleted)
{
  if (ranges->count >= MAX_HUNK_RANGES)
    {
      ranges->overflow = 1;
      return;
    }
  ranges->first[ranges->count] = first;
  ranges->last[ranges->count] = last;
  ranges->deleted[ranges->count] = deleted;
  ranges->count++;
}

/* A splice moves every line after it, so ranges already recorded for
   lines at or past from_line shift by the same delta. A splice that
   lands inside an earlier range grows that range's tail instead: its
   first lines stayed put while the rest moved. Deleted ranges never
   grow; their extent is history, not living lines. */
static void
shift_hunk_ranges (HunkRanges *ranges, long from_line, long delta)
{
  size_t index;

  if (delta == 0)
    return;
  for (index = 0; index < ranges->count; index++)
    if (ranges->first[index] >= from_line)
      {
        ranges->first[index] += delta;
        ranges->last[index] += delta;
      }
    else if (!ranges->deleted[index] && ranges->last[index] >= from_line)
      ranges->last[index] += delta;
}

/* The status suffix naming each hunk's lines: " (hunk 1: line 3, hunk 2:
   lines 7-9, hunk 3: deleted line 12)". Silent when the patch touched
   several files or the range table overflowed, where bare numbers would
   mislead more than help. */
static void
render_hunk_ranges (const HunkRanges *ranges, char *output, size_t capacity)
{
  size_t index;
  size_t used = 0;

  output[0] = 0;
  if (ranges->multi || ranges->overflow || ranges->count == 0)
    return;
  for (index = 0; index < ranges->count; index++)
    {
      /* 64 holds even the widest %ld pair with room for the label. */
      char span[64];
      char entry[128];
      const char *lead = index == 0 ? " (" : ", ";
      size_t length;

      if (ranges->first[index] == ranges->last[index])
        snprintf (span, sizeof (span), "line %ld", ranges->first[index]);
      else
        snprintf (span, sizeof (span), "lines %ld-%ld", ranges->first[index],
                  ranges->last[index]);
      if (ranges->deleted[index])
        snprintf (entry, sizeof (entry), "%shunk %zu: deleted %s", lead, index + 1, span);
      else
        snprintf (entry, sizeof (entry), "%shunk %zu: %s", lead, index + 1, span);
      length = strlen (entry);
      if (used + length + 2 > capacity)
        {
          output[0] = 0;
          return;
        }
      memcpy (output + used, entry, length);
      used += length;
    }
  output[used++] = ')';
  output[used] = 0;
}

/* Five lines around a near-miss, numbered and escaped, joined with a
   literal \n so a single-line status still shows where each line
   begins: the agent sees the real whitespace without re-reading. */
static void
render_near_snippet (const char *content, int near_line, char *output, size_t capacity)
{
  const char *line = content;
  int number = 1;
  int shown = 0;
  size_t used = 0;

  output[0] = 0;
  while (number < near_line - 2)
    {
      const char *end = strchr (line, '\n');

      if (end == NULL)
        return;
      line = end + 1;
      number++;
    }
  while (shown < 5 && *line != 0)
    {
      const char *end = strchr (line, '\n');
      size_t length = end != NULL ? (size_t)(end - line) : strlen (line);
      char rendered[192];
      char entry[224];
      size_t entry_length;
      int written;

      escape_line (line, length, rendered, sizeof (rendered));
      written = snprintf (entry, sizeof (entry), "%s%d\t%s", shown == 0 ? "" : "\\n", number,
                          rendered);
      if (written < 0)
        return;
      entry_length = (size_t)written;
      if (entry_length >= sizeof (entry))
        entry_length = sizeof (entry) - 1;
      if (used + entry_length + 1 >= capacity)
        break;
      memcpy (output + used, entry, entry_length);
      used += entry_length;
      shown++;
      number++;
      if (end == NULL)
        break;
      line = end + 1;
    }
  output[used] = 0;
}

/* Locate a line that consists of exactly the marker text. */
static const char *
find_marker_line (const char *start, const char *marker)
{
  const char *line = start;
  size_t marker_length = strlen (marker);

  while (*line != 0)
    {
      const char *end = strchr (line, '\n');
      size_t length = end != NULL ? (size_t)(end - line) : strlen (line);

      if (length == marker_length && memcmp (line, marker, length) == 0)
        return line;
      if (end == NULL)
        return NULL;
      line = end + 1;
    }
  return NULL;
}

/* Replace the block at `position` with `replacement`, keeping whole-line
   structure: the newline that ended the old block also ends the new one. */
static int
splice_block (const char *content, const char *position, size_t replaced_length, const char *replacement,
              size_t replacement_length, char *result, size_t capacity)
{
  size_t head = (size_t)(position - content);
  size_t tail_start = head + replaced_length;
  size_t tail_length;
  size_t grown = replacement_length + (replacement_length > 0 ? 1 : 0);

  if (content[tail_start] == '\n')
    tail_start++;
  tail_length = strlen (content + tail_start);
  if (head + grown + tail_length + 1 > capacity)
    return -1;
  memcpy (result, content, head);
  memcpy (result + head, replacement, replacement_length);
  if (replacement_length > 0)
    result[head + replacement_length] = '\n';
  memcpy (result + head + grown, content + tail_start, tail_length);
  result[head + grown + tail_length] = 0;
  return 0;
}

static int
load_patchable_file (const char *resolved, char *content, size_t capacity, int *exists)
{
  FILE *file;
  size_t length;

  *exists = 0;
  file = fopen (resolved, "rb");
  if (file == NULL)
    return errno == ENOENT ? 0 : -1;
  *exists = 1;
  length = fread (content, 1, capacity - 1, file);
  if (ferror (file) != 0)
    {
      fclose (file);
      errno = EIO;
      return -1;
    }
  if (fgetc (file) != EOF)
    {
      fclose (file);
      errno = EFBIG;
      return -1;
    }
  fclose (file);
  if (memchr (content, '\0', length) != NULL)
    {
      errno = EILSEQ;
      return -1;
    }
  content[length] = 0;
  return 0;
}

/* Create every directory on the way to `resolved`'s parent that does not
   exist yet: a create hunk may target a new directory chain, and the
   directories only come to life here, inside the apply step that the
   approval boundary already gated. Mode 0777 defers to the umask, the
   same deal a terminal `mkdir -p` offers. Directories the undo journal
   later unlinks files from stay behind — undo restores file state, not
   directory state. */
static int
make_parent_directories (const char *resolved)
{
  char parent[PATH_MAX];
  size_t length = strlen (resolved);
  size_t index;

  if (length == 0 || length >= sizeof (parent))
    return -1;
  memcpy (parent, resolved, length + 1);
  for (index = 1; index < length; index++)
    if (parent[index] == '/')
      {
        parent[index] = 0;
        if (mkdir (parent, 0777) < 0 && errno != EEXIST)
          {
            parent[index] = '/';
            return -1;
          }
        parent[index] = '/';
      }
  return 0;
}

static int
save_patched_file (const char *resolved, const char *content)
{
  char temp[PATH_MAX + 32];
  struct stat info;
  FILE *file;
  size_t length = strlen (content);
  int fd;
  int saved_errno;

  /* Write the new content to a sibling temporary file (same directory,
     so the final rename cannot cross a filesystem boundary), push the
     bytes to disk, then swap the file into place. The rename is atomic:
     a crash, a full disk, or a kill mid-write leaves the original file
     byte-for-byte intact instead of truncated or partial, and readers
     see either the old content or the new one, never a mix. */
  if (make_parent_directories (resolved) < 0)
    return -1;
  snprintf (temp, sizeof (temp), "%s.tmp.%ld", resolved, (long) getpid ());
  file = fopen (temp, "wb");
  if (file == NULL)
    return -1;
  if (fwrite (content, 1, length, file) != length || fflush (file) != 0)
    {
      saved_errno = errno != 0 ? errno : EIO;
      fclose (file);
      unlink (temp);
      errno = saved_errno;
      return -1;
    }
  fd = fileno (file);
  if (fd < 0)
    {
      saved_errno = errno;
      fclose (file);
      unlink (temp);
      errno = saved_errno;
      return -1;
    }
  /* The rename replaces the directory entry, so it would otherwise
     give the target the fresh file's default mode; copy the mode the
     original had. New files keep the default mode. */
  if (stat (resolved, &info) == 0 && fchmod (fd, info.st_mode & 07777) != 0)
    {
      saved_errno = errno;
      fclose (file);
      unlink (temp);
      errno = saved_errno;
      return -1;
    }
  if (fsync (fd) != 0)
    {
      saved_errno = errno;
      fclose (file);
      unlink (temp);
      errno = saved_errno;
      return -1;
    }
  if (fclose (file) != 0)
    {
      saved_errno = errno;
      unlink (temp);
      errno = saved_errno;
      return -1;
    }
  if (rename (temp, resolved) != 0)
    {
      saved_errno = errno;
      unlink (temp);
      errno = saved_errno;
      return -1;
    }
  return 0;
}

/* Copy source into destination, marking a cut with "..." when it does not
   fit; the patch summary can list more paths than the status line holds. */
static void
copy_status_text (const char *source, char *destination, size_t capacity)
{
  size_t length = strlen (source);

  if (length >= capacity)
    length = capacity > 3 ? capacity - 4 : 0;
  memcpy (destination, source, length);
  if (source[length] != 0)
    {
      memcpy (destination + length, "...", 3);
      length += 3;
    }
  destination[length] = 0;
}

/* Append one path to a comma-separated list, skipping a repeat of the
   last entry: consecutive hunks usually repeat one file. */
static void
append_path_list (char *list, size_t capacity, const char *path, size_t *length, size_t *last)
{
  if (*length != 0 && strcmp (list + *last, path) == 0)
    return;
  {
    int written = snprintf (list + *length, capacity - *length, "%s%s", *length == 0 ? "" : ", ", path);

    if (written >= 0 && (size_t)written < capacity - *length)
      {
        *last = *length + (*length == 0 ? 0 : 2);
        *length += (size_t)written;
      }
  }
}

/* A REPLACE line that is itself a version control conflict marker means
   the model copied a conflicted working file or a foreign patch envelope
   into its hunk. The build's own checks would catch it a full round
   later; rejecting here answers in the same round. The block markers
   themselves ("<<<<<<< SEARCH", ">>>>>>> REPLACE") stay legal as
   content — documentation and test fixtures legitimately carry them —
   and `=======` is flagged only as an exact line, since it is the block
   divider shape. Returns the offending line start and its length, or
   NULL. */
static const char *
conflict_marker_line (const char *block, size_t length, size_t *line_length)
{
  static const char open_marker[] = "<<<<<<< SEARCH";
  static const char close_marker[] = ">>>>>>> REPLACE";
  const char *cursor = block;
  const char *end = block + length;

  while (cursor < end)
    {
      const char *line_end = memchr (cursor, '\n', (size_t) (end - cursor));
      size_t span = line_end != NULL ? (size_t) (line_end - cursor) : (size_t) (end - cursor);

      if (span >= 7
          && (memcmp (cursor, "<<<<<<<", 7) == 0 || memcmp (cursor, ">>>>>>>", 7) == 0))
        {
          if (!((span == sizeof (open_marker) - 1 && memcmp (cursor, open_marker, span) == 0)
                || (span == sizeof (close_marker) - 1 && memcmp (cursor, close_marker, span) == 0)))
            {
              *line_length = span;
              return cursor;
            }
        }
      else if (span == 7 && memcmp (cursor, "=======", 7) == 0)
        {
          *line_length = span;
          return cursor;
        }
      if (line_end == NULL)
        break;
      cursor = line_end + 1;
    }
  return NULL;
}

int
tool_apply_patch (const char *root, const char *patch, ToolResult *result)
{
  static char content[MAX_PATCHABLE_FILE + 2 * MAX_PATCH + 64];
  static char scratch[MAX_PATCHABLE_FILE + 2 * MAX_PATCH + 64];
  static const char search_marker[] = "<<<<<<< SEARCH";
  static const char divide_marker[] = "=======";
  static const char replace_marker[] = ">>>>>>> REPLACE";
  const size_t buffer_capacity = sizeof (content);
  char resolved[PATH_MAX];
  char current_path[PATH_MAX];
  char loaded_path[PATH_MAX];
  char display_path[PATH_MAX];
  char touched[4 * PATH_MAX];
  char persisted[4 * PATH_MAX];
  char first_change[MAX_LEDGER_CMD];
  const char *line = patch;
  HunkRanges ranges;
  size_t touched_length = 0;
  size_t touched_last = 0;
  size_t persisted_length = 0;
  size_t persisted_last = 0;
  size_t hunks = 0;
  long added = 0;
  long removed = 0;
  int loaded_exists = 0;
  int loaded = 0;
  int dirty = 0;
  int failed = 0;

  result->body = NULL;
  result->body_length = 0;
  result->failed = 0;
  current_path[0] = 0;
  loaded_path[0] = 0;
  display_path[0] = 0;
  touched[0] = 0;
  persisted[0] = 0;
  first_change[0] = 0;
  ranges.count = 0;
  ranges.multi = 0;
  ranges.overflow = 0;
  while (*line != 0)
    {
      const char *end = strchr (line, '\n');
      size_t length = end != NULL ? (size_t)(end - line) : strlen (line);

      if (length == sizeof (search_marker) - 1 && memcmp (line, search_marker, length) == 0)
        {
          const char *search_begin = end != NULL ? end + 1 : line + length;
          const char *divide = find_marker_line (search_begin, divide_marker);
          const char *replace_begin;
          const char *closing;
          const char *search;
          const char *replace;
          size_t search_length;
          size_t replace_length;

          if (divide == NULL)
            {
              snprintf (result->status, sizeof (result->status),
                        "Error: hunk %zu is missing its '=======' divider.", hunks + 1);
              failed = 1;
              break;
            }
          search = search_begin;
          search_length = (size_t)(divide - search_begin);
          if (search_length > 0)
            search_length--; /* the newline before the divider is not content */
          replace_begin = divide + sizeof (divide_marker) - 1;
          if (*replace_begin == '\r')
            replace_begin++;
          if (*replace_begin == '\n')
            replace_begin++;
          closing = find_marker_line (replace_begin, replace_marker);
          if (closing == NULL)
            {
              snprintf (result->status, sizeof (result->status),
                        "Error: hunk %zu is missing its '>>>>>>> REPLACE' marker.", hunks + 1);
              failed = 1;
              break;
            }
          replace = replace_begin;
          replace_length = (size_t)(closing - replace_begin);
          if (replace_length > 0)
            replace_length--;
          if (first_change[0] == 0 && replace_length > 0)
            {
              /* The worklog's recognition line: the first line the
                 patch wrote, bounded here and truncated again when
                 stored. */
              size_t change_length = replace_length;
              const char *newline = memchr (replace, '\n', replace_length);

              if (newline != NULL)
                change_length = (size_t)(newline - replace);
              if (change_length >= sizeof (first_change))
                change_length = sizeof (first_change) - 1;
              memcpy (first_change, replace, change_length);
              first_change[change_length] = 0;
            }
          line = closing + sizeof (replace_marker) - 1;
          if (*line == '\r')
            line++;
          if (*line == '\n')
            line++;

          if (current_path[0] == 0)
            {
              snprintf (result->status, sizeof (result->status),
                        "Error: hunk %zu has no file path line before '<<<<<<< SEARCH'.", hunks + 1);
              failed = 1;
              break;
            }
          if (tool_confine_writable_path (root, current_path, resolved, sizeof (resolved)) < 0)
            {
              confine_refusal (current_path, root, result->status, sizeof (result->status));
              failed = 1;
              break;
            }
          {
            size_t marker_length = 0;
            const char *marker = conflict_marker_line (replace, replace_length, &marker_length);

            if (marker != NULL)
              {
                char rendered[96];
                long patch_line = 1;
                const char *walk;

                for (walk = patch; walk < marker; walk++)
                  if (*walk == '\n')
                    patch_line++;
                escape_line (marker, marker_length, rendered, sizeof (rendered));
                snprintf (result->status, sizeof (result->status),
                          "Error: hunk %zu adds a version control conflict marker at patch line %ld: "
                          "\"%s\"; resolve the conflict and resend the hunk without the marker lines.",
                          hunks + 1, patch_line, rendered);
                failed = 1;
                break;
              }
          }
          if (!loaded || strcmp (resolved, loaded_path) != 0)
            {
              if (loaded && dirty)
                {
                  if (save_patched_file (loaded_path, content) < 0)
                    {
                      snprintf (result->status, sizeof (result->status), "Error: cannot write %s: %s", loaded_path,
                                strerror (errno));
                      failed = 1;
                      break;
                    }
                  append_path_list (persisted, sizeof (persisted), display_path, &persisted_length, &persisted_last);
                }
              if (load_patchable_file (resolved, content, buffer_capacity, &loaded_exists) < 0)
                {
                  snprintf (result->status, sizeof (result->status), "Error: cannot load %s: %s", current_path,
                            strerror (errno));
                  failed = 1;
                  break;
                }
              snprintf (loaded_path, sizeof (loaded_path), "%s", resolved);
              snprintf (display_path, sizeof (display_path), "%s", current_path);
              loaded = 1;
              dirty = 0;
              /* A second file is beginning, so the ranges recorded so
                 far belong to a different file's lines: bare numbers
                 would mislead, and the status detail bows out. */
              if (hunks > 0)
                ranges.multi = 1;
            }
          if (search_length == 0 && replace_length == 0)
            {
              snprintf (result->status, sizeof (result->status),
                        "Error: hunk %zu has an empty SEARCH and an empty REPLACE block.", hunks + 1);
              failed = 1;
              break;
            }
          if (search_length == 0)
            {
              if (loaded_exists)
                {
                  snprintf (result->status, sizeof (result->status),
                            "Error: %s already exists; give SEARCH lines to edit it instead.", current_path);
                  failed = 1;
                  break;
                }
              memcpy (content, replace, replace_length);
              content[replace_length] = '\n';
              content[replace_length + 1] = 0;
              loaded_exists = 1;
              dirty = 1;
              /* The created file is this hunk's whole body, so the hunk
                 spans it from its first line. */
              record_hunk_range (&ranges, 1, count_lines (replace, replace_length), 0);
            }
          else
            {
              int occurrences;
              const char *position = find_line_block (content, search, search_length, &occurrences);

              if (!loaded_exists)
                {
                  snprintf (result->status, sizeof (result->status),
                            "Error: %s does not exist; use an empty SEARCH block to create it.", current_path);
                  failed = 1;
                  break;
                }
              if (occurrences == 0)
                {
                  int near_line = 0;
                  const char *near = find_line_block_relaxed (content, search, search_length, &near_line);

                  if (near != NULL)
                    {
                      const char *content_end = content + strlen (content);
                      const char *near_end = memchr (near, '\n', (size_t)(content_end - near));
                      size_t near_length = near_end != NULL ? (size_t)(near_end - near)
                                                            : (size_t)(content_end - near);
                      char rendered[96];
                      char message[PATH_MAX + 512];
                      char snippet[1024];

                      escape_line (near, near_length, rendered, sizeof (rendered));
                      snprintf (message, sizeof (message),
                                "Error: SEARCH text of hunk %zu not found in %s; it matches line %d except for "
                                "whitespace: the file has \"%s\" there (a tab appears as \\t). Copy the whitespace "
                                "exactly, tabs included.",
                                hunks + 1, current_path, near_line, rendered);
                      render_near_snippet (content, near_line, snippet, sizeof (snippet));
                      if (snippet[0] != 0)
                        {
                          size_t used = strlen (message);

                          if (used + 1 < sizeof (message))
                            snprintf (message + used, sizeof (message) - used,
                                      " The lines there are \"%s\".", snippet);
                        }
                      copy_status_text (message, result->status, sizeof (result->status));
                    }
                  else
                    {
                      snprintf (result->status, sizeof (result->status),
                                "Error: SEARCH text of hunk %zu not found in %s; re-read the file and copy the lines "
                                "exactly.",
                                hunks + 1, current_path);
                    }
                  failed = 1;
                  break;
                }
              if (occurrences > 1)
                {
                  snprintf (result->status, sizeof (result->status),
                            "Error: SEARCH text of hunk %zu matches %d locations in %s; add surrounding lines to "
                            "make it unique.",
                            hunks + 1, occurrences, current_path);
                  failed = 1;
                  break;
                }
              if (splice_block (content, position, search_length, replace, replace_length, scratch,
                                buffer_capacity)
                  < 0)
                {
                  snprintf (result->status, sizeof (result->status),
                            "Error: patching %s would exceed the %d byte file limit.", current_path,
                            MAX_PATCHABLE_FILE);
                  failed = 1;
                  break;
                }
              {
                /* The position still points into the pre-splice content,
                   so take the line numbers before the copy overwrites
                   them; the replace block then owns exactly the lines the
                   search block occupied, and everything below moved by the
                   difference. */
                long first_line = line_number_at (content, (size_t)(position - content));
                long search_lines = count_lines (search, search_length);
                long replace_lines = count_lines (replace, replace_length);

                shift_hunk_ranges (&ranges, first_line, replace_lines - search_lines);
                if (replace_length == 0)
                  record_hunk_range (&ranges, first_line, first_line + search_lines - 1, 1);
                else
                  record_hunk_range (&ranges, first_line, first_line + replace_lines - 1, 0);
              }
              memcpy (content, scratch, strlen (scratch) + 1);
              dirty = 1;
            }
          /* Consecutive hunks usually repeat one file; list each path once. */
          append_path_list (touched, sizeof (touched), current_path, &touched_length, &touched_last);
          hunks++;
          added += count_lines (replace, replace_length);
          removed += count_lines (search, search_length);
        }
      else
        {
          /* Non-marker lines between hunks name the file that follows. */
          if (length > 0 && length < sizeof (current_path))
            {
              memcpy (current_path, line, length);
              current_path[length] = 0;
            }
          line = end != NULL ? end + 1 : line + length;
        }
    }
  if (loaded && dirty && !failed && save_patched_file (loaded_path, content) < 0)
    {
      snprintf (result->status, sizeof (result->status), "Error: cannot write %s: %s", loaded_path, strerror (errno));
      failed = 1;
      dirty = 0; /* the write error already explains itself; no rollback to report */
    }
  if (hunks == 0 && !failed)
    {
      snprintf (result->status, sizeof (result->status), "Error: the patch contains no SEARCH/REPLACE hunks.");
      result->failed = 1;
      return 0;
    }
  if (failed)
    {
      if (persisted_length != 0)
        {
          char suffix[4 * PATH_MAX + 32];

          snprintf (suffix, sizeof (suffix), " Files already patched: %s.", persisted);
          copy_status_text (suffix, result->status + strlen (result->status),
                            sizeof (result->status) - strlen (result->status));
        }
      if (loaded && dirty)
        {
          char suffix[PATH_MAX + 96];

          snprintf (suffix, sizeof (suffix), " Changes to %s were rolled back; resend all of its hunks.",
                    display_path);
          copy_status_text (suffix, result->status + strlen (result->status),
                            sizeof (result->status) - strlen (result->status));
        }
      result->failed = 1;
      return 0;
    }
  if (!undo_quiet)
    {
      /* The worklog entry: one per successfully applied patch call, so a
         compacted model still knows which files it already edited
         without re-reading each one after compaction. The same success
         records the undo journal entry: the patch verbatim plus the op
         list derived right here, so /undo never re-decides what a hunk
         meant. */
      msg_note_patch (touched, hunks, first_change);
      journal_note (patch, touched, hunks, first_change);
    }
  {
    char summary[4 * PATH_MAX + 192];
    char detail[1024];

    snprintf (summary, sizeof (summary), "[patch applied: %zu hunk%s, +%ld -%ld lines] to %s", hunks,
              hunks == 1 ? "" : "s", added, removed, touched);
    /* The per-hunk line ranges let the next edit aim straight at the
       post-patch lines instead of re-reading to rediscover them. */
    render_hunk_ranges (&ranges, detail, sizeof (detail));
    if (detail[0] != 0)
      copy_status_text (detail, summary + strlen (summary), sizeof (summary) - strlen (summary));
    copy_status_text (summary, result->status, sizeof (result->status));
  }
  return 0;
}

/* The undo journal: /undo's machinery. Every successfully applied patch
   is recorded here verbatim together with the typed op list derived
   from it at record time - an edit hunk's inverse is the same hunk with
   SEARCH and REPLACE swapped, an empty-SEARCH hunk created its file so
   the inverse is an unlink, and an empty-REPLACE hunk deleted lines no
   SEARCH/REPLACE patch can put back, so that entry refuses instead of
   guessing. The engine reverts entries newest-first by building the
   inverse patch and sending it through tool_apply_patch itself, so path
   confinement, the rename-atomic save, and every error message stay the
   patch code's, never a copy. Terminal and job mutations are not
   journaled: those stay irreversible outside git. */

/* Marker lines of a hunk, shared by the walker and the inverse builder.
   The applier keeps its own copies; these must simply agree with them. */
static const char undo_search_marker[] = "<<<<<<< SEARCH";
static const char undo_divide_marker[] = "=======";
static const char undo_replace_marker[] = ">>>>>>> REPLACE";

/* One hunk as sliced out of a recorded patch: the path line in force
   when the hunk opened, plus the verbatim SEARCH and REPLACE bodies
   with their final newline stripped, exactly as the applier measures
   them. */
typedef struct
{
  const char *path;
  size_t path_length;
  const char *search;
  size_t search_length;
  const char *replace;
  size_t replace_length;
} HunkSlice;

/* Walk a patch the way the applier does and slice out every complete
   SEARCH/REPLACE hunk. Lines outside hunks set the current path, the
   way the applier demands one before the first marker; blank lines keep
   the previous path. Returns the number of hunks sliced, stopping at
   `capacity`; the caller compares that with the applier's hunk count to
   catch both truncation and any text the walk reads differently. Zero
   means the text holds no complete hunk at all. */
static size_t
patch_walk_hunks (const char *patch, HunkSlice *slices, size_t capacity)
{
  const char *line = patch;
  const char *path = NULL;
  size_t path_length = 0;
  size_t count = 0;
  int state = 0; /* 0 between hunks, 1 inside SEARCH, 2 inside REPLACE */
  const char *search = NULL;
  const char *search_end = NULL;
  const char *replace = NULL;

  while (*line != 0)
    {
      const char *newline = strchr (line, '\n');
      size_t length = newline != NULL ? (size_t)(newline - line) : strlen (line);
      const char *next = newline != NULL ? newline + 1 : line + length;

      if (length > 0 && line[length - 1] == '\r')
        length--;
      if (state == 0)
        {
          if (length == sizeof (undo_search_marker) - 1
              && memcmp (line, undo_search_marker, length) == 0)
            {
              search = next;
              state = 1;
            }
          else if (length > 0)
            {
              path = line;
              path_length = length;
            }
        }
      else if (state == 1)
        {
          if (length == sizeof (undo_divide_marker) - 1
              && memcmp (line, undo_divide_marker, length) == 0)
            {
              search_end = line;
              replace = next;
              state = 2;
            }
        }
      else if (length == sizeof (undo_replace_marker) - 1
               && memcmp (line, undo_replace_marker, length) == 0)
        {
          if (count < capacity && path != NULL)
            {
              HunkSlice *slice = &slices[count];

              slice->path = path;
              slice->path_length = path_length;
              slice->search = search;
              slice->search_length = (size_t)(search_end - search);
              slice->replace = replace;
              slice->replace_length = (size_t)(line - replace);
              if (slice->search_length > 0 && slice->search[slice->search_length - 1] == '\n')
                slice->search_length--;
              if (slice->replace_length > 0 && slice->replace[slice->replace_length - 1] == '\n')
                slice->replace_length--;
              count++;
            }
          state = 0;
        }
      line = next;
    }
  if (state != 0)
    return 0;
  return count;
}

/* The journal itself: a bounded ring, newest entry last. At MAX_UNDO
   the oldest entry drops off rather than the stack growing. */
static JournalEntry undo_journal[MAX_UNDO];
static size_t undo_depth;

/* Bounded copy that always terminates the destination; the lengths are
   already known, and snprintf with "%s" would only let the compiler
   warn about truncation it cannot see coming. */
static void
undo_copy (char *destination, size_t capacity, const char *source)
{
  size_t copy = source != NULL ? strlen (source) : 0;

  if (capacity == 0)
    return;
  if (copy >= capacity)
    copy = capacity - 1;
  if (copy > 0)
    memcpy (destination, source, copy);
  destination[copy] = 0;
}

/* Append one finished report line, truncating at the bound; the report
   is advisory text for the human, never parsed. */
static void
undo_append (char *report, size_t report_capacity, const char *text)
{
  size_t used = strlen (report);

  if (used + 1 >= report_capacity)
    return;
  copy_status_text (text, report + used, report_capacity - used);
}

/* Accumulate one reverted entry's touched list into the HUMAN UNDID
   message's path collection, the same ", " separator append_path_list
   uses, truncating at the bound: the message is a notification, and the
   corrected worklog pin remains the authoritative list. */
static void
undo_paths_append (char *paths, size_t paths_capacity, const char *touched)
{
  size_t used = strlen (paths);
  size_t copy = strlen (touched);

  if (used + 3 >= paths_capacity)
    return;
  if (used > 0)
    {
      paths[used++] = ',';
      paths[used++] = ' ';
      paths[used] = 0;
    }
  if (used + copy >= paths_capacity)
    copy = paths_capacity - used - 1;
  if (copy > 0)
    memcpy (paths + used, touched, copy);
  paths[used + copy] = 0;
}

/* Fill the newest journal slot from one applied (or replayed) patch and
   derive its typed op list; the ring drops the oldest entry first when
   full. Returns the entry, or NULL when the patch is not recordable. */
static JournalEntry *
journal_push (const char *patch, const char *touched, size_t hunks, const char *first)
{
  JournalEntry *entry;
  HunkSlice slices[MAX_UNDO_OPS];
  size_t walked;
  size_t index;

  if (patch == NULL || patch[0] == 0 || hunks == 0)
    return NULL;
  if (undo_depth == MAX_UNDO)
    {
      memmove (&undo_journal[0], &undo_journal[1], sizeof (JournalEntry) * (MAX_UNDO - 1));
      undo_depth = MAX_UNDO - 1;
    }
  entry = &undo_journal[undo_depth];
  undo_copy (entry->patch, sizeof (entry->patch), patch);
  undo_copy (entry->touched, sizeof (entry->touched), touched);
  undo_copy (entry->first, sizeof (entry->first), first);
  entry->hunks = hunks;
  walked = patch_walk_hunks (entry->patch, slices, MAX_UNDO_OPS);
  entry->op_count = walked;
  entry->invertible = (walked > 0 && walked < MAX_UNDO_OPS && walked == hunks);
  for (index = 0; index < walked; index++)
    {
      size_t copy = slices[index].path_length;

      if (copy >= sizeof (entry->ops[index].path))
        copy = sizeof (entry->ops[index].path) - 1;
      memcpy (entry->ops[index].path, slices[index].path, copy);
      entry->ops[index].path[copy] = 0;
      entry->ops[index].kind = slices[index].search_length == 0 ? UNDO_CREATE
        : (slices[index].replace_length == 0 ? UNDO_INSERT : UNDO_EDIT);
      if (entry->ops[index].kind == UNDO_INSERT)
        entry->invertible = 0;
    }
  undo_depth++;
  return entry;
}

/* Record one applied patch: push the journal entry, then persist the
   _undo session record through msg.c so --continue can rebuild the
   stack. Called from the apply success path only; the undo engine sets
   undo_quiet so its own inverse patches never reach this. */
static void
journal_note (const char *patch, const char *touched, size_t hunks, const char *first)
{
  JournalEntry *entry = journal_push (patch, touched, hunks, first);

  if (entry == NULL)
    return;
  msg_note_undo (entry->patch, entry->touched, entry->hunks, entry->first);
}

/* Drop the entry at `index`, shifting the newer entries down onto it. */
static void
journal_pop (size_t index)
{
  if (index >= undo_depth)
    return;
  memmove (&undo_journal[index], &undo_journal[index + 1],
           sizeof (JournalEntry) * (undo_depth - index - 1));
  undo_depth--;
}

/* Build the inverse of one journaled patch: every hunk with both bodies
   non-empty is re-emitted with SEARCH and REPLACE swapped, and the path
   lines are regenerated so a multi-file patch stays multi-file. Create
   hunks are skipped here - they become unlinks once the inverse has
   applied - and insert hunks never reach the engine, because the entry
   refuses first. Returns 0, or -1 when the inverse does not fit. */
static int
build_inverse_patch (HunkSlice *slices, size_t slice_count, char *inverse, size_t capacity)
{
  size_t used = 0;
  size_t index;
  const char *last_path = NULL;
  size_t last_path_length = 0;

  inverse[0] = 0;
  for (index = 0; index < slice_count; index++)
    {
      const HunkSlice *slice = &slices[index];
      size_t needed;

      if (slice->search_length == 0 || slice->replace_length == 0)
        continue;
      needed = slice->replace_length + slice->search_length + 4
        + (sizeof (undo_search_marker) - 1) + (sizeof (undo_divide_marker) - 1)
        + (sizeof (undo_replace_marker) - 1);
      if (slice->path != last_path || slice->path_length != last_path_length)
        needed += slice->path_length + 1;
      if (used + needed + 1 > capacity)
        return -1;
      if (slice->path != last_path || slice->path_length != last_path_length)
        {
          memcpy (inverse + used, slice->path, slice->path_length);
          used += slice->path_length;
          inverse[used++] = '\n';
          last_path = slice->path;
          last_path_length = slice->path_length;
        }
      memcpy (inverse + used, undo_search_marker, sizeof (undo_search_marker) - 1);
      used += sizeof (undo_search_marker) - 1;
      inverse[used++] = '\n';
      memcpy (inverse + used, slice->replace, slice->replace_length);
      used += slice->replace_length;
      inverse[used++] = '\n';
      memcpy (inverse + used, undo_divide_marker, sizeof (undo_divide_marker) - 1);
      used += sizeof (undo_divide_marker) - 1;
      inverse[used++] = '\n';
      memcpy (inverse + used, slice->search, slice->search_length);
      used += slice->search_length;
      inverse[used++] = '\n';
      memcpy (inverse + used, undo_replace_marker, sizeof (undo_replace_marker) - 1);
      used += sizeof (undo_replace_marker) - 1;
      inverse[used] = 0;
    }
  return 0;
}

long
tool_undo (const char *root, long count, char *report, size_t report_capacity, char *paths,
           size_t paths_capacity)
{
  static char inverse[MAX_PATCH];
  HunkSlice slices[MAX_UNDO_OPS];
  long reverted = 0;
  size_t examined = 0;
  size_t position;

  if (report == NULL || report_capacity == 0)
    return 0;
  report[0] = 0;
  if (paths != NULL && paths_capacity > 0)
    paths[0] = 0;
  if (undo_depth == 0)
    {
      undo_append (report, report_capacity,
                   "[undo] nothing to revert: no search_replace patch has been applied this session.\n");
      return 0;
    }
  if (count < 1)
    count = 1;
  if ((size_t)count > undo_depth)
    {
      char bounds[128];

      snprintf (bounds, sizeof (bounds),
                "[undo] the journal holds %zu entr%s; reverting all of them.\n", undo_depth,
                undo_depth == 1 ? "y" : "ies");
      undo_append (report, report_capacity, bounds);
      count = (long)undo_depth;
    }
  /* Newest first: `position` walks from the journal's top down, one
     entry per pass whether that entry reverted or refused, so a
     refusal never wedges the run on a single entry. `number` is the
     stack position tool_undo_list shows, 1 meaning most recent. */
  position = undo_depth;
  while (examined < (size_t)count && position > 0)
    {
      JournalEntry *entry = &undo_journal[position - 1];
      size_t number = examined + 1;
      size_t walked;
      size_t edits = 0;
      size_t op;
      int unlink_failed = 0;
      char line[4 * PATH_MAX + 256];

      if (!entry->invertible)
        {
          const char *offender = NULL;
          size_t scan;

          for (scan = 0; scan < entry->op_count; scan++)
            if (entry->ops[scan].kind == UNDO_INSERT)
              offender = entry->ops[scan].path;
          if (offender != NULL)
            snprintf (line, sizeof (line),
                      "[undo] entry %zu refused: the patch deleted lines from %s, and no SEARCH/REPLACE patch can put them back; resend those lines as an instruction instead.\n",
                      number, offender);
          else
            snprintf (line, sizeof (line),
                      "[undo] entry %zu refused: its %zu hunks exceed the journal's limit of %d ops per patch.\n",
                      number, entry->hunks, MAX_UNDO_OPS);
          undo_append (report, report_capacity, line);
          examined++;
          position--;
          continue;
        }
      walked = patch_walk_hunks (entry->patch, slices, MAX_UNDO_OPS);
      if (walked != entry->hunks)
        {
          snprintf (line, sizeof (line),
                    "[undo] entry %zu refused: the recorded patch cannot be re-read.\n", number);
          undo_append (report, report_capacity, line);
          examined++;
          position--;
          continue;
        }
      if (build_inverse_patch (slices, walked, inverse, sizeof (inverse)) < 0)
        {
          snprintf (line, sizeof (line),
                    "[undo] entry %zu refused: its inverse patch is too large to build.\n", number);
          undo_append (report, report_capacity, line);
          examined++;
          position--;
          continue;
        }
      if (inverse[0] != 0)
        {
          ToolResult result;
          int applied;

          result.body = NULL;
          result.body_length = 0;
          result.status[0] = 0;
          result.failed = 0;
          /* Confinement and the rename-atomic save stay the patch
             code's: the engine only swaps the bodies and resubmits. The
             quiet flag keeps this run out of the worklog and the
             journal. */
          undo_quiet = 1;
          applied = tool_apply_patch (root, inverse, &result);
          undo_quiet = 0;
          if (applied != 0 || result.failed)
            {
              snprintf (line, sizeof (line), "[undo] entry %zu could not be reverted: %s\n", number,
                        result.status);
              undo_append (report, report_capacity, line);
              examined++;
              position--;
              continue;
            }
        }
      /* The inverse applied (or the patch only created files); now
         remove what it created. The order matters when one patch
         created a file and then edited it: the inverse reverts the edit
         first, and the unlink removes what is left. */
      for (op = 0; op < entry->op_count; op++)
        {
          if (entry->ops[op].kind != UNDO_CREATE)
            continue;
          {
            char resolved[PATH_MAX];

            if (tool_confine_writable_path (root, entry->ops[op].path, resolved, sizeof (resolved)) < 0)
              {
                snprintf (line, sizeof (line),
                          "[undo] entry %zu could not delete %s: the path resolves outside the workspace scope.\n",
                          number, entry->ops[op].path);
                undo_append (report, report_capacity, line);
                unlink_failed = 1;
              }
            else if (remove (resolved) != 0 && errno != ENOENT)
              {
                snprintf (line, sizeof (line), "[undo] entry %zu could not delete %s: %s\n", number,
                          entry->ops[op].path, strerror (errno));
                undo_append (report, report_capacity, line);
                unlink_failed = 1;
              }
          }
        }
      if (unlink_failed)
        {
          /* Any file edits are already reverted; the entry stays on the
             journal so the lines above are the whole truth. */
          examined++;
          position--;
          continue;
        }
      for (op = 0; op < entry->op_count; op++)
        {
          if (entry->ops[op].kind == UNDO_EDIT)
            edits++;
          else if (entry->ops[op].kind == UNDO_CREATE)
            {
              snprintf (line, sizeof (line), "[undo] deleted %s.\n", entry->ops[op].path);
              undo_append (report, report_capacity, line);
            }
        }
      if (edits > 0)
        {
          snprintf (line, sizeof (line), "[undo] reverted %zu hunk%s in %s.\n", edits,
                    edits == 1 ? "" : "s", entry->touched);
          undo_append (report, report_capacity, line);
        }
      msg_note_undo_pop (entry->touched, entry->hunks, entry->first);
      if (paths != NULL && paths_capacity > 0)
        undo_paths_append (paths, paths_capacity, entry->touched);
      journal_pop (position - 1);
      examined++;
      position--;
      reverted++;
      /* The next-older entry shifted into this slot; position-- lands
         on it for the next pass. The counters advance on success too:
         a popped slot keeps its stale bytes, so re-reading it would
         re-apply an inverse that already landed - a phantom refusal
         for an edit, an infinite loop for a create. */
    }
  /* Partial completion is the honest failure the brief pins: the
     refusal lines above name what held, and this is the summary line
     the partial-failure copy rides on. */
  if (examined > (size_t)reverted)
    {
      char line[160];

      snprintf (line, sizeof (line),
                "[undo] reverted %ld of %zu; entries that refused stay applied — git is the full-fidelity "
                "undo.\n",
                reverted, examined);
      undo_append (report, report_capacity, line);
    }
  return reverted;
}

const char *
tool_undo_list (void)
{
  static char render[MAX_UNDO * (4 * PATH_MAX + 256) + 256];
  size_t used = 0;
  size_t index;

  if (undo_depth == 0)
    return NULL;
  render[0] = 0;
  /* Newest first, numbered from the top: entry 1 is the most recent
     patch, the one a plain /undo reverts. */
  for (index = undo_depth; index > 0; index--)
    {
      const JournalEntry *entry = &undo_journal[index - 1];
      size_t number = undo_depth - index + 1;
      char line[4 * PATH_MAX + 256];

      if (entry->first[0] != 0)
        snprintf (line, sizeof (line), "[undo %zu] %zu hunk%s to %s (first change: %s)\n", number,
                  entry->hunks, entry->hunks == 1 ? "" : "s", entry->touched, entry->first);
      else
        snprintf (line, sizeof (line), "[undo %zu] %zu hunk%s to %s\n", number, entry->hunks,
                  entry->hunks == 1 ? "" : "s", entry->touched);
      copy_status_text (line, render + used, sizeof (render) - used);
      used = strlen (render);
    }
  /* A full stack is the moment the bound becomes the human's business:
     the oldest entry already dropped, and list is where they look
     before asking for it. */
  if (undo_depth == MAX_UNDO)
    {
      char line[128];

      snprintf (line, sizeof (line),
                "[undo] stack holds the %d most recent patches; older ones are git's to undo\n", MAX_UNDO);
      copy_status_text (line, render + used, sizeof (render) - used);
    }
  return render;
}

size_t
tool_undo_count (void)
{
  return undo_depth;
}

int
tool_undo_restore (const char *patch, const char *touched, const char *first, size_t hunks)
{
  return journal_push (patch, touched, hunks, first) != NULL ? 0 : -1;
}

void
tool_undo_restore_pop (const char *touched, size_t hunks, const char *first)
{
  const char *files = touched != NULL ? touched : "";
  const char *recognition = first != NULL ? first : "";
  size_t index = undo_depth;

  while (index > 0)
    {
      index--;
      if (undo_journal[index].hunks == hunks && strcmp (undo_journal[index].touched, files) == 0
          && strcmp (undo_journal[index].first, recognition) == 0)
        {
          journal_pop (index);
          return;
        }
    }
}

void
tool_undo_relog (void)
{
  size_t index;

  /* Oldest first, so the rewritten transcript replays in application
     order: replay appends at the stack's top, so index 0 must be
     logged first or the rebuilt journal comes out reversed — bare
     /undo would revert the oldest patch instead of the newest. */
  for (index = 0; index < undo_depth; index++)
    msg_note_undo (undo_journal[index].patch, undo_journal[index].touched, undo_journal[index].hunks,
                   undo_journal[index].first);
}

void
tool_undo_clear (void)
{
  undo_depth = 0;
}

/* Helper for tool_patch_codex_markers: the remainder after a full
   Begin/End marker must be blank, so ordinary path lines that merely
   start like the envelope are not flagged. */
static int
rest_is_blank (const char *text, size_t length)
{
  size_t index;

  for (index = 0; index < length; index++)
    if (text[index] != ' ' && text[index] != '\r')
      return 0;
  return 1;
}

/* Codex-format detection: walk the patch's outside-block lines with
   the same marker rules the preflight uses and report the first line
   carrying the Codex envelope markers. Only lines outside SEARCH and
   REPLACE blocks are examined — the block bodies are content, and
   documentation or fixtures may legitimately quote the Codex markers
   as data. Returns 1 with `offender` holding the marker line
   (truncated to fit); 0 when no envelope marker is present. */
int
tool_patch_codex_markers (const char *patch, char *offender, size_t offender_capacity)
{
  static const char search_marker[] = "<<<<<<< SEARCH";
  static const char divide_marker[] = "=======";
  static const char replace_marker[] = ">>>>>>> REPLACE";
  static const char begin_marker[] = "*** Begin Patch";
  static const char end_marker[] = "*** End Patch";
  static const char add_marker[] = "*** Add File: ";
  static const char update_marker[] = "*** Update File: ";
  static const char delete_marker[] = "*** Delete File: ";
  const char *line = patch;

  while (*line != 0)
    {
      const char *end = strchr (line, '\n');
      size_t length = end != NULL ? (size_t)(end - line) : strlen (line);
      int codex = 0;

      if (length == sizeof (search_marker) - 1 && memcmp (line, search_marker, length) == 0)
        {
          const char *search_begin = end != NULL ? end + 1 : line + length;
          const char *divide = find_marker_line (search_begin, divide_marker);

          if (divide == NULL)
            return 0; /* malformed: the applier or preflight reports it */
          {
            const char *replace_begin = divide + sizeof (divide_marker) - 1;
            const char *closing;

            if (*replace_begin == '\r')
              replace_begin++;
            if (*replace_begin == '\n')
              replace_begin++;
            closing = find_marker_line (replace_begin, replace_marker);
            if (closing == NULL)
              return 0;
            line = closing + sizeof (replace_marker) - 1;
            if (*line == '\r')
              line++;
            if (*line == '\n')
              line++;
            continue;
          }
        }
      if (length >= 4 && memcmp (line, "*** ", 4) == 0)
        {
          if (length >= sizeof (begin_marker) - 1 && memcmp (line, begin_marker, sizeof (begin_marker) - 1) == 0)
            codex = rest_is_blank (line + sizeof (begin_marker) - 1, length - (sizeof (begin_marker) - 1));
          else if (length >= sizeof (end_marker) - 1 && memcmp (line, end_marker, sizeof (end_marker) - 1) == 0)
            codex = rest_is_blank (line + sizeof (end_marker) - 1, length - (sizeof (end_marker) - 1));
          else if (length >= sizeof (add_marker) - 1 && memcmp (line, add_marker, sizeof (add_marker) - 1) == 0)
            codex = 1;
          else if (length >= sizeof (update_marker) - 1 && memcmp (line, update_marker, sizeof (update_marker) - 1) == 0)
            codex = 1;
          else if (length >= sizeof (delete_marker) - 1 && memcmp (line, delete_marker, sizeof (delete_marker) - 1) == 0)
            codex = 1;
        }
      if (codex)
        {
          if (length >= offender_capacity)
            length = offender_capacity - 1;
          memcpy (offender, line, length);
          offender[length] = 0;
          return 1;
        }
      line = end != NULL ? end + 1 : line + length;
    }
  return 0;
}

/* Pre-approval scope check: walk the patch's path lines with the same
   marker rules the applier uses and report the first path that escapes
   the workspace, so the human is never asked to approve a patch that
   would refuse midway (or worse, half-apply and then refuse). */
int
tool_patch_confined (const char *root, const char *patch, char *offender, size_t offender_capacity)
{
  static const char search_marker[] = "<<<<<<< SEARCH";
  static const char divide_marker[] = "=======";
  static const char replace_marker[] = ">>>>>>> REPLACE";
  const char *line = patch;

  while (*line != 0)
    {
      const char *end = strchr (line, '\n');
      size_t length = end != NULL ? (size_t)(end - line) : strlen (line);

      if (length == sizeof (search_marker) - 1 && memcmp (line, search_marker, length) == 0)
        {
          const char *search_begin = end != NULL ? end + 1 : line + length;
          const char *divide = find_marker_line (search_begin, divide_marker);

          if (divide == NULL)
            return 0; /* the applier reports the malformed hunk */
          {
            const char *replace_begin = divide + sizeof (divide_marker) - 1;
            const char *closing;

            if (*replace_begin == '\r')
              replace_begin++;
            if (*replace_begin == '\n')
              replace_begin++;
            closing = find_marker_line (replace_begin, replace_marker);
            if (closing == NULL)
              return 0;
            line = closing + sizeof (replace_marker) - 1;
            if (*line == '\r')
              line++;
            if (*line == '\n')
              line++;
          }
        }
      else
        {
          if (length > 0)
            {
              char resolved[PATH_MAX];

              if (length >= offender_capacity)
                length = offender_capacity - 1;
              memcpy (offender, line, length);
              offender[length] = 0;
              if (tool_confine_writable_path (root, offender, resolved, sizeof (resolved)) < 0)
                return -1;
            }
          line = end != NULL ? end + 1 : line + length;
        }
    }
  return 0;
}
