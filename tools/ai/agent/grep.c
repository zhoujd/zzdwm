/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The grep side of the search pair: a line-by-line POSIX extended
   regex matcher riding the walker and .gitignore engine from find.c,
   the rg-driven engine with its silent fall back to the in-process
   search, and the `ai grep` command-line form. Depends only on
   libc; AI_SEARCH_ENGINE=external opts into host rg exactly the way
   find.c documents for fd. */

#define _GNU_SOURCE

#include <errno.h>
#include <fnmatch.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "config.h"
#include "find.h"
#include "grep.h"

/* Context rows: a grep that asks for context holds the unemitted lines
   between matches so one reply can pin the text around a hit — the
   model then holds exact SEARCH text without a follow-up read_file.
   The ring is static like the tool's own output buffer: the walk is
   single-threaded and grep_file never recurses, so one ring serves
   every file, reset per file through its locals. A neighbor line
   longer than MAX_CONTEXT_LINE simply is not context — a match row is
   never buffered, so only neighbors pay this bound, and a
   line-limit-sized ring would outweigh the capture it feeds. */
#define MAX_GREP_CONTEXT 16
#define MAX_CONTEXT_LINE 4096

typedef struct
{
  long number;
  size_t length;
  char text[MAX_CONTEXT_LINE];
} ContextRow;

static ContextRow context_ring[MAX_GREP_CONTEXT];

/* One path:line:text row, with the -- separator first when context
   mode left unemitted lines between it and the previous row — a gap is
   either more non-matching lines than the context asked for or a line
   too long to be one. Returns 1 when the row landed, 0 when snprintf
   failed and the row is dropped whole, and -1 when the capture window
   ran out, leaving the truncation flag to the caller. */
static int
emit_grep_row (const char *relative, long number, const char *text, size_t length, int context,
               long *last_emitted, WalkState *state, char *output)
{
  size_t room;
  int used;

  if (context > 0 && *last_emitted > 0 && number > *last_emitted + 1)
    {
      room = TOOL_OUTPUT_SIZE - state->captured;
      used = snprintf (output + state->captured, room + 1, "--\n");
      if (used < 0 || (size_t)used > room)
        return -1;
      state->captured += (size_t)used;
    }
  room = TOOL_OUTPUT_SIZE - state->captured;
  used = snprintf (output + state->captured, room + 1, "%s:%ld:%.*s\n", relative, number, (int)length,
                   text);
  if (used < 0)
    return 0;
  if ((size_t)used > room)
    return -1;
  state->captured += (size_t)used;
  *last_emitted = number;
  return 1;
}

/* Grep one file. getline keeps NUL bytes visible (fgets would hide them
   behind strlen), so a binary file is detected and skipped whole rather
   than matched through its printable stretches; the return is 1 for a
   skipped binary file. Lines longer than MAX_TOOL_LINE are skipped
   unmatched: matching a truncated line could report a false hit or miss
   a real one past the cut. Matching lines print whole or not at all:
   one that would not fit the remaining window ends the capture with the
   truncation flag set. Context (0: none) buffers the last few unemitted
   lines ahead of each match and owes the same count after it, so a hit
   arrives with its neighbors already in the reply; context rows count
   against the capture but never as matches. */
static int
grep_file (const char *absolute, const char *relative, regex_t *expression, int context, WalkState *state,
           char *output)
{
  FILE *file = fopen (absolute, "r");
  char *line = NULL;
  size_t capacity = 0;
  ssize_t length;
  long number = 0;
  long before = state->matches;
  long last_emitted = 0;
  int ring_count = 0;
  int ring_next = 0;
  int after = 0;
  int stop = 0;
  int binary = 0;

  if (file == NULL)
    return 0; /* unreadable entries are skipped, like rg's quiet ones */
  while ((length = getline (&line, &capacity, file)) >= 0)
    {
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
        {
          if (context > 0)
            {
              if (after > 0)
                {
                  if (emit_grep_row (relative, number, line, (size_t)length, context, &last_emitted,
                                     state, output) < 0)
                    {
                      state->truncated = 1;
                      break;
                    }
                  after--;
                }
              else if (length < (ssize_t) MAX_CONTEXT_LINE)
                {
                  ContextRow *slot = &context_ring[ring_next];

                  slot->number = number;
                  slot->length = (size_t)length;
                  memcpy (slot->text, line, (size_t)length + 1);
                  ring_next = (ring_next + 1) % context;
                  if (ring_count < context)
                    ring_count++;
                }
            }
          continue;
        }
      {
        int index;
        int oldest = ring_count > 0 ? ((ring_next - ring_count) % context + context) % context : 0;
        int emitted;

        /* Before-context: the held lines precede the match, oldest
           first, and the ring empties into the reply. */
        for (index = 0; index < ring_count; index++)
          {
            const ContextRow *held = &context_ring[(oldest + index) % context];

            if (emit_grep_row (relative, held->number, held->text, held->length, context, &last_emitted,
                               state, output) < 0)
              {
                state->truncated = 1;
                stop = 1;
                break;
              }
          }
        if (stop)
          break;
        ring_count = 0;
        emitted = emit_grep_row (relative, number, line, (size_t)length, context, &last_emitted, state,
                                 output);
        if (emitted < 0)
          {
            state->truncated = 1;
            break;
          }
        if (emitted > 0)
          state->matches++;
        after = context;
      }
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
           int context, WalkState *state, char *output)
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
          if (grep_file (absolute, relative, expression, context, state, output) != 0)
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
            walk_grep (child_absolute, child_relative, depth + 1, expression, glob, context, state, output);
          else if (S_ISREG (child_info.st_mode))
            {
              if (glob[0] != 0 && !glob_matches (glob, child_relative))
                continue;
              state->searched++;
              if (grep_file (child_absolute, child_relative, expression, context, state, output) != 0)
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
      if (!glob_matches (sink->glob, path))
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
          keep = glob_matches (glob, row + file_offset);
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
  time_t deadline = search_deadline ();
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

int
tool_grep (const char *root, const char *path, const char *pattern, const char *glob, int case_fold,
           int context, ToolResult *result)
{
  static char output[TOOL_OUTPUT_SIZE + 1];
  char resolved[PATH_MAX];
  char relative[PATH_MAX];
  regex_t expression;
  char compile_error[192];
  WalkState state;
  int compiled;

  if (context < 0)
    context = 0;
  else if (context > MAX_GREP_CONTEXT)
    context = MAX_GREP_CONTEXT;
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
  /* The external engine pays off on directory sweeps; a lone file
     stays with the in-process reader, and a directory sweep falls back
     to it on any engine trouble. Context rides the built-in walker
     too: rg's -C stream carries match and context rows in one shape,
     so the row filter would count neighbors as matches and the status
     tallies would lie — and a sweep's context rows would spend the
     capture on files the pattern never hit. */
  {
    struct stat info;

    if (context == 0 && search_engine_external () && stat (resolved, &info) == 0 && S_ISDIR (info.st_mode)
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
  walk_grep (resolved, relative, 0, &expression, glob, context, &state, output);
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

/* The `ai grep` command line: the tool's engine as a standalone
   command, rows on stdout and the truncation note on stderr. The
   exit status is grep's own contract: 0 a match, 1 none, 2 an
   error. */
static void
grep_usage (FILE *stream)
{
  fprintf (stream,
           "Usage: ai grep [-i] [-g GLOB] PATTERN [PATH]\n"
           "\n"
           "Search file contents with a POSIX extended regular expression matched\n"
           "per line; rows are path:line:text relative to PATH (default \".\"). A\n"
           "directory is searched recursively, a single file as itself. Hidden\n"
           "entries and symlinks are skipped, binary files are skipped whole, and\n"
           ".gitignore rules apply inside a git repository; output is capped like\n"
           "the tool's, with the truncation note on stderr. With -C, context rows\n"
           "ride the same shape and a -- row separates disjoint groups.\n"
           "\n"
           "  -i          match case-insensitively\n"
           "  -g GLOB     only search files whose path matches GLOB ({c,h} alternates)\n"
           "  -C N        show N lines of context around each match (max 16)\n"
           "  -h, --help  show this help\n"
           "\n"
           "With AI_SEARCH_ENGINE=external host rg answers instead, falling back to\n"
           "the built-in walker on any trouble. The switch reads the environment and\n"
           "~/.ai/settings.json, the environment winning.\n");
}

int
grep_main (int argc, char **argv)
{
  ToolResult result;
  const char *pattern;
  const char *search = ".";
  const char *glob = "";
  char absolute[PATH_MAX];
  char root[PATH_MAX];
  char entry[PATH_MAX];
  struct stat info;
  int case_fold = 0;
  int context = 0;
  int index = 1;

  while (index < argc && argv[index][0] == '-' && argv[index][1] != 0)
    {
      const char *option = argv[index];

      if (strcmp (option, "--") == 0)
        {
          index++;
          break;
        }
      if (strcmp (option, "-i") == 0)
        case_fold = 1;
      else if (strcmp (option, "-h") == 0 || strcmp (option, "--help") == 0)
        {
          grep_usage (stdout);
          return 0;
        }
      else if (strcmp (option, "-g") == 0 && index + 1 < argc)
        glob = argv[++index];
      else if (strcmp (option, "-C") == 0 && index + 1 < argc)
        {
          char *end = NULL;
          long value = strtol (argv[++index], &end, 10);

          if (end == argv[index] || *end != 0 || value < 0)
            {
              grep_usage (stderr);
              return 2;
            }
          /* The top is the engine's own clamp, shared with the tool; the
             bound here also keeps the cast into an int exact for any
             long the operator types. */
          if (value > MAX_GREP_CONTEXT)
            value = MAX_GREP_CONTEXT;
          context = (int)value;
        }
      else
        {
          grep_usage (stderr);
          return 2;
        }
      index++;
    }
  if (index >= argc)
    {
      grep_usage (stderr);
      return 2;
    }
  pattern = argv[index++];
  if (index < argc)
    search = argv[index++];
  if (index < argc)
    {
      grep_usage (stderr);
      return 2;
    }
  /* The same settings layers every other surface reads: the env object
     may name AI_SEARCH_ENGINE, and a malformed ~/.ai/settings.json is
     a hard error, not a silent built-in search. */
  if (config_load () < 0)
    return 2;
  if (realpath (search, absolute) == NULL || stat (absolute, &info) != 0)
    {
      fprintf (stderr, "ai grep: cannot search %s: %s\n", search, strerror (errno));
      return 2;
    }
  if (S_ISDIR (info.st_mode))
    {
      snprintf (root, sizeof (root), "%s", absolute);
      snprintf (entry, sizeof (entry), ".");
    }
  else
    {
      /* A single file: the parent is the root and the name is the
         path, so rows carry the file's own name. */
      size_t split = strlen (absolute);

      while (split > 0 && absolute[split - 1] != '/')
        split--;
      snprintf (root, sizeof (root), "%.*s", (int)(split > 1 ? split - 1 : 1), absolute);
      snprintf (entry, sizeof (entry), "%s", absolute + split);
    }
  if (tool_grep (root, entry, pattern, glob, case_fold, context, &result) < 0 || result.failed)
    {
      fprintf (stderr, "ai grep: %s\n", result.status);
      return 2;
    }
  fwrite (result.body, 1, result.body_length, stdout);
  if (strstr (result.status, "truncated") != NULL)
    fprintf (stderr, "ai grep: %s\n", result.status);
  return result.body_length > 0 ? 0 : 1;
}
