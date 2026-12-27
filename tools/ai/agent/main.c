/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <libgen.h>

// Extern declarations
extern int ai_main (int argc, char **argv);
extern int tui_main (int argc, char **argv);
extern int editor_main (int argc, char **argv);
extern int viewer_main (int argc, char **argv);
extern int grep_main (int argc, char **argv);
extern int find_main (int argc, char **argv);

// Forward declarations
static int run_backend (int argc, char *argv[]);
static int run_tui (int argc, char *argv[]);
static int run_editor (int argc, char *argv[]);
static int run_viewer (int argc, char *argv[]);

int
main (int argc, char *argv[])
{
  // Extract the base executable filename from argv[0]
  char *prog_name = basename (argv[0]);

  // Wide-character widths (CJK input editing) need the environment locale
  setlocale (LC_ALL, "");

  // Symlink Name Detection
  if (strcmp (prog_name, "ai-tui") == 0)
    {
      return run_tui (argc, argv);
    }
  if (strcmp (prog_name, "ai-editor") == 0)
    {
      return run_editor (argc, argv);
    }
  if (strcmp (prog_name, "ai-viewer") == 0)
    {
      return run_viewer (argc, argv);
    }
  if (strcmp (prog_name, "ai-grep") == 0)
    {
      return grep_main (argc, argv);
    }
  if (strcmp (prog_name, "ai-find") == 0)
    {
      return find_main (argc, argv);
    }
  // Explicit CLI Subcommand Fallback
  if (argc > 1)
    {
      if (strcmp (argv[1], "tui") == 0)
        {
          return tui_main (argc - 1, argv + 1);
        }
      if (strcmp (argv[1], "editor") == 0)
        {
          return editor_main (argc - 1, argv + 1);
        }
      if (strcmp (argv[1], "viewer") == 0)
        {
          return viewer_main (argc - 1, argv + 1);
        }
      if (strcmp (argv[1], "grep") == 0)
        {
          return grep_main (argc - 1, argv + 1);
        }
      if (strcmp (argv[1], "find") == 0)
        {
          return find_main (argc - 1, argv + 1);
        }
    }
  // Notify user of TUI availability; --help lists the subcommands
  if (argc < 2)
    {
      printf ("Run `%s tui` to launch the terminal user interface\n", argv[0]);
    }
  return run_backend (argc, argv);
}

int
run_backend (int argc, char *argv[])
{
  return ai_main (argc, argv);
}

int
run_tui (int argc, char *argv[])
{
  return tui_main (argc, argv);
}

int
run_editor (int argc, char *argv[])
{
  return editor_main (argc, argv);
}

int
run_viewer (int argc, char *argv[])
{
  return viewer_main (argc, argv);
}
