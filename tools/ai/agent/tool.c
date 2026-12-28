/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Built-in file tools: read_file, list_dir, search_replace, and
   write_file. They take validated paths instead of shell lines, so
   workspace enforcement is containment (tool_confine_path) rather
   than lexical scanning of command text — variable expansion, command
   substitution, and encoded payloads never reach a shell through
   them. The module itself depends only on libc: results come back
   through ToolResult and the caller owns the approval boundary and
   the conversation. The read-only search pair lives beside this
   module in grep.c and find.c, built on the same containment, the
   same ToolResult contract, and the same walker budgets. */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "msg.h"
#include "tool.h"
#include "roots.h"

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
   which survives context compaction. The search modules (grep.c,
   find.c) report it too, so the message stays one voice. */
void
tool_confine_refusal (const char *path, const char *root, char *status, size_t capacity)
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
      tool_confine_refusal (path, root, result->status, sizeof (result->status));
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

/* The per-file clause both a multi-path section header and the joined
   top status print: exactly the shapes the single-path status uses, so
   a section reads like a single reply about that one file. */
static void
read_section_clause (char *buffer, size_t capacity, const char *path, long rows, long total,
                     long overflow_line)
{
  if (total == 0)
    snprintf (buffer, capacity, "%s, 0 lines", path);
  else if (rows == total)
    snprintf (buffer, capacity, "%s, %ld line%s", path, rows, rows == 1 ? "" : "s");
  else if (rows > 0)
    snprintf (buffer, capacity, "%s, lines 1-%ld of %ld", path, rows, total);
  else if (overflow_line > 0)
    snprintf (buffer, capacity, "%s, 0 of %ld lines: line %ld is longer than the output window", path, total,
              overflow_line);
  else
    /* Rows were skipped with none captured and no single overlong line:
     the shared budget ended this file's section before its first row. */
    snprintf (buffer, capacity, "%s, 0 of %ld lines: output budget exhausted", path, total);
}

int
tool_read_files (const char *root, const char *const *paths, size_t path_count,
                 ToolResult *result, unsigned char *delivered)
{
  static char output[TOOL_OUTPUT_SIZE + 1];
  static char section[TOOL_OUTPUT_SIZE + 1];
  char resolved[PATH_MAX];
  size_t captured = 0;
  size_t used = 13;
  size_t index;
  int status_truncated = 0;

  result->body = output;
  result->body_length = 0;
  result->failed = 0;
  memset (delivered, 0, path_count);
  /* Containment is a whole-call gate: one escaping path refuses the
     call with the single-path refusal shape naming it, so a multi-file
     read never half-executes across a boundary the model tried to
     cross. */
  for (index = 0; index < path_count; index++)
    if (tool_confine_path (root, paths[index], resolved, sizeof (resolved)) < 0)
      {
        tool_confine_refusal (paths[index], root, result->status, sizeof (result->status));
        result->failed = 1;
        return 0;
      }
  /* The top status joins one clause per file as each section lands. */
  memcpy (result->status, "[files read: ", used);
  for (index = 0; index < path_count; index++)
    {
      char line[MAX_TOOL_LINE];
      char clause[PATH_MAX + 160];
      char header[PATH_MAX + 192];
      long number = 0;
      long rows = 0;
      long overflow_line = 0;
      int counting = 0;
      size_t section_captured = 0;
      /* Room for the section's own header whatever shape it takes, so a
         captured row never displaces the line that names its range. */
      size_t reserve = strlen (paths[index]) + 192;
      size_t budget = sizeof (output) - 1 - captured;
      size_t bound = budget > reserve ? budget - reserve : 0;
      FILE *file;

      /* The pre-flight proved containment; resolve again for the open. */
      tool_confine_path (root, paths[index], resolved, sizeof (resolved));
      file = fopen (resolved, "rb");
      if (file != NULL)
        {
          while (fgets (line, sizeof (line), file) != NULL)
            {
              size_t length = strlen (line);
              char numbered[MAX_TOOL_LINE + 32];
              size_t row_used;

              number++;
              if (counting)
                continue;
              while (length > 0 && line[length - 1] == '\n')
                length--;
              row_used = (size_t)snprintf (numbered, sizeof (numbered), "%ld\t%.*s\n", number, (int)length, line);
              if (row_used >= sizeof (numbered))
                row_used = sizeof (numbered) - 1;
              if (section_captured + row_used > bound)
                {
                  /* A row that could not fit even an empty window is the
                     single-path overlong line; anything else is the
                     shared budget ending this section on a whole line. */
                  if (rows == 0 && row_used > sizeof (output) - 1)
                    overflow_line = number;
                  counting = 1;
                  continue;
                }
              memcpy (section + section_captured, numbered, row_used);
              section_captured += row_used;
              rows++;
            }
          fclose (file);
          read_section_clause (clause, sizeof (clause), paths[index], rows, number, overflow_line);
          snprintf (header, sizeof (header), "[file read: %s]\n", clause);
        }
      else
        {
          /* An unreadable member is a per-file section; the readable
             files still return, exactly as a partial patch apply
             reports per hunk. */
          int length = snprintf (header, sizeof (header), "Error: cannot read %s: %s\n", paths[index],
                                 strerror (errno));
          snprintf (clause, sizeof (clause), "%s, unreadable", paths[index]);
          /* A would-be length past the buffer means the error line was
             truncated in place — drop it rather than report half an
             error; the budget check below owns the fits-the-budget
             decision. */
          if (length < 0 || (size_t)length >= sizeof (header))
            header[0] = 0;
        }
      {
        size_t header_length = strlen (header);
        if (header_length + section_captured <= budget)
          {
            memcpy (output + captured, header, header_length);
            memcpy (output + captured + header_length, section, section_captured);
            captured += header_length + section_captured;
          }
        /* Else even the header no longer fits the shared budget: the
           section is dropped and the joined status alone carries the
           file's clause. */
      }
      delivered[index] = rows > 0;
      {
        int written = snprintf (result->status + used, sizeof (result->status) - used, "%s%s", index ? "; " : "",
                                clause);
        if (written < 0 || (size_t)written >= sizeof (result->status) - used)
          status_truncated = 1;
        else
          used += (size_t)written;
      }
    }
  if (!status_truncated)
    {
      if (snprintf (result->status + used, sizeof (result->status) - used, "]") < 0)
        status_truncated = 1;
    }
  if (status_truncated)
    /* The joined clauses overflowed the status line: the count form
       keeps it bounded, while every section header in the body still
       names its file's range. */
    snprintf (result->status, sizeof (result->status), "[files read: %zu paths]", path_count);
  output[captured] = 0;
  result->body_length = captured;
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
      tool_confine_refusal (path, root, result->status, sizeof (result->status));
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
  /* The separator before >>>>>>> REPLACE is conditional: the applier
     strips exactly one final newline from the block, so when the body
     brings its own terminator an extra separator would leave that
     newline standing as a blank line, and the create path's appended
     terminator would double it. With the separator emitted only when
     the body lacks one, the created file ends with exactly one
     trailing newline for every body shape. */
  {
    size_t content_length = strlen (content);

    used = (size_t)snprintf (buffer, capacity, "%s\n<<<<<<< SEARCH\n=======\n%s%s>>>>>>> REPLACE\n", path,
                             content,
                             content_length > 0 && content[content_length - 1] == '\n' ? "" : "\n");
  }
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
              tool_confine_refusal (current_path, root, result->status, sizeof (result->status));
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
