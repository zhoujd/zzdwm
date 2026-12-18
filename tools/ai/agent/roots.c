/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The registered extra-directory roots (see roots.h). The list is
   module-private state filled once by roots_register — the
   request_configure precedent: ai.c pushes the settled values in, and
   every scope layer reads them back through the narrow accessors
   below, so no layer holds an extern into another. */

#define _GNU_SOURCE

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cli.h"
#include "config.h"
#include "def.h"
#include "roots.h"

/* The Makefile hands every header to the compiler on its own, where
   musl hides PATH_MAX from a bare -std=c11 unit; glibc always defines
   it. */
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* Two built-ins plus the settings and --add-dir grants at their own
   cap (MAX_ADD_DIRECTORIES each). */
#define MAX_ROOTS (2 + 2 * MAX_ADD_DIRECTORIES)

static struct
{
  char path[PATH_MAX];
  int read_write;
  int builtin;
} roots[MAX_ROOTS];
static int roots_total;

static int
root_registered (const char *path)
{
  int index;

  for (index = 0; index < roots_total; index++)
    if (strcmp (roots[index].path, path) == 0)
      return 1;
  return 0;
}

/* Store one root; bounds are checked here as well as at the call sites
   so the plain strcpy below cannot overflow. A duplicate of an
   already-registered root drops out — the layers read the set, not
   the list. */
static int
register_root (const char *path, int read_write, int builtin)
{
  if (strlen (path) >= sizeof (roots[0].path))
    return -1;
  if (root_registered (path))
    return 0;
  if (roots_total == MAX_ROOTS)
    return -1;
  strcpy (roots[roots_total].path, path);
  roots[roots_total].read_write = read_write;
  roots[roots_total].builtin = builtin;
  roots_total++;
  return 0;
}

/* Resolve one operator grant the way -C resolves its directory:
   realpath against the launch directory, and a hard error when the
   path does not resolve or is not a directory — a grant a typo made
   unusable must never pass silently, and a non-directory root would
   make Landlock's rule setup fail and drop the whole sandbox. */
static int
resolve_grant (const char *path, char *resolved, size_t capacity)
{
  struct stat info;

  if (realpath (path, resolved) == NULL)
    {
      fprintf (stderr, "error: cannot resolve extra directory %s: %s\n", path, strerror (errno));
      return -1;
    }
  if (strlen (resolved) >= capacity)
    {
      fprintf (stderr, "error: extra directory %s resolves too long\n", path);
      return -1;
    }
  if (stat (resolved, &info) != 0 || !S_ISDIR (info.st_mode))
    {
      fprintf (stderr, "error: extra directory %s is not a directory\n", path);
      return -1;
    }
  return 0;
}

int
roots_register (int scoped)
{
  char resolved[PATH_MAX];
  const char *home;
  int index;

  /* The /tmp scratch root, read-write at the file-tools and filter
     layers: Landlock already grants terminal children exactly that
     scratch (no exec, no device nodes), and the system prompt already
     directs scratch there, so the other two layers stop dissenting.
     The realpath keeps the containment tests honest on systems where
     /tmp is a symlink. */
  if (register_root (realpath ("/tmp", resolved) != NULL ? resolved : "/tmp", 1, 1) < 0)
    return -1;
  /* The projects tree, read-only for file tools: transcripts and
     memories readable through the whole tree, writes refused there —
     the single memory-directory exemption read_file carried,
     generalized and retired. The path registers as built, not
     resolved, because the tree may not exist yet on a fresh install;
     this matches the exemption it retires, which compared the same
     literal path, and Landlock skips a missing tree anyway. */
  home = getenv ("HOME");
  if (home != NULL && home[0] != 0)
    {
      char projects[PATH_MAX];

      if (snprintf (projects, sizeof (projects), "%s/.ai/projects", home) < (int)sizeof (projects)
          && register_root (projects, 0, 1) < 0)
        return -1;
    }
  if (!scoped)
    return 0;
  /* The operator grants, settings first and then --add-dir, each
     resolved before the workspace chdir so a relative path means the
     launch shell's sibling. */
  for (index = 0; index < config_additional_directory_count (); index++)
    {
      if (resolve_grant (config_additional_directory (index), resolved, sizeof (resolved)) < 0)
        return -1;
      if (register_root (resolved, 1, 0) < 0)
        return -1;
    }
  for (index = 0; index < cli_add_dir_count (); index++)
    {
      if (resolve_grant (cli_add_dir_path (index), resolved, sizeof (resolved)) < 0)
        return -1;
      if (register_root (resolved, 1, 0) < 0)
        return -1;
    }
  return 0;
}

int
roots_count (void)
{
  return roots_total;
}

const char *
roots_path (int index)
{
  return index >= 0 && index < roots_total ? roots[index].path : NULL;
}

int
roots_read_write (int index)
{
  return index >= 0 && index < roots_total ? roots[index].read_write : 0;
}

int
roots_builtin (int index)
{
  return index >= 0 && index < roots_total ? roots[index].builtin : 0;
}

int
roots_operator_granted (void)
{
  int index;

  for (index = 0; index < roots_total; index++)
    if (!roots[index].builtin)
      return 1;
  return 0;
}

/* Append text to the render under construction, stopping at the
   bound; the terminator is always kept. */
static void
append_piece (char *buffer, size_t capacity, size_t *length, const char *text)
{
  size_t text_length = strlen (text);

  if (*length + text_length >= capacity)
    text_length = capacity - *length - 1;
  if (text_length == 0)
    return;
  memcpy (buffer + *length, text, text_length);
  *length += text_length;
  buffer[*length] = 0;
}

static void
render_root (char *buffer, size_t capacity, size_t *length, const char *path, int read_write,
             int with_separator)
{
  char piece[PATH_MAX + 24];

  if (with_separator)
    append_piece (buffer, capacity, length, ", ");
  snprintf (piece, sizeof (piece), "%s (%s)", path, read_write ? "read-write" : "read-only");
  append_piece (buffer, capacity, length, piece);
}

void
roots_render (char *buffer, size_t capacity)
{
  size_t length = 0;
  int index;

  buffer[0] = 0;
  for (index = 0; index < roots_total; index++)
    render_root (buffer, capacity, &length, roots[index].path, roots[index].read_write, index != 0);
}

void
roots_render_granted (char *buffer, size_t capacity, const char *scope_root)
{
  size_t length = 0;
  int index;

  buffer[0] = 0;
  append_piece (buffer, capacity, &length, "granted roots: ");
  render_root (buffer, capacity, &length, scope_root, 1, 0);
  for (index = 0; index < roots_total; index++)
    render_root (buffer, capacity, &length, roots[index].path, roots[index].read_write, 1);
}
