/* SPDX-License-Identifier: GPL-3.0-or-later */
/* help.c - shared help text for the ai and ai tui command lines. */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "help.h"

/* Option groups, in print order. */
typedef enum
{
  HELP_GROUP_WORKSPACE,
  HELP_GROUP_SESSION,
  HELP_GROUP_MODEL,
  HELP_GROUP_MAINTENANCE,
  HELP_GROUP_COUNT
} HelpGroup;

/* One option: the flag column, its description, the group it prints
   under, and the surfaces that accept it. Table order is print order,
   and each string exists once however many surfaces print it. */
typedef struct
{
  const char *flags;
  const char *desc;
  HelpGroup group;
  int surfaces;
} HelpOption;

static const HelpOption help_options[] = {
  { "-C, --cwd <dir>", "Set the workspace directory",
    HELP_GROUP_WORKSPACE, HELP_CLI | HELP_TUI },
  { "--add-dir <dir>", "Grant read-write access outside -C (up to 8)",
    HELP_GROUP_WORKSPACE, HELP_CLI | HELP_TUI },
  { "--full-access", "Run commands without approval",
    HELP_GROUP_WORKSPACE, HELP_CLI | HELP_TUI },
  { "--no-shell", "File tools and task_state only; no terminal or job tools",
    HELP_GROUP_WORKSPACE, HELP_CLI },
  { "--no-vcs", "Block git commit, tag, and push; the commit-convention\n"
    "gate (no git merge, no attribution footers) is default-on\n"
    "and stays on with or without this flag",
    HELP_GROUP_WORKSPACE, HELP_CLI },
  { "--no-lisp-tools", "Strip plugin-defined tools from the model's tool list",
    HELP_GROUP_WORKSPACE, HELP_CLI },
  { "--no-ask", "Remove ask_user tool; model never asks questions",
    HELP_GROUP_WORKSPACE, HELP_CLI | HELP_TUI },
  { "--no-agents", "Skip the workspace-root AGENTS.md instructions",
    HELP_GROUP_WORKSPACE, HELP_CLI | HELP_TUI },
  { "-S, --session <name>", "Save under ~/.ai/projects/<workspace>/<name>.jsonl",
    HELP_GROUP_SESSION, HELP_CLI | HELP_TUI },
  { "--continue", "Resume the newest saved session, or -S <name>'s",
    HELP_GROUP_SESSION, HELP_CLI | HELP_TUI },
  { "--resume <file>", "Resume a specific session file",
    HELP_GROUP_SESSION, HELP_CLI | HELP_TUI },
  { "-f <file>", "Attach a text file (up to 8 times)",
    HELP_GROUP_SESSION, HELP_CLI | HELP_TUI },
  { "-l, --load <file>", "Evaluate a Lisp file at startup (up to 8, in order)",
    HELP_GROUP_SESSION, HELP_CLI | HELP_TUI },
  { "-m, --model <name>", "Override AI_MODEL for this run",
    HELP_GROUP_MODEL, HELP_CLI | HELP_TUI },
  { "--think <level>", "Override AI_THINKING (off, low, high, max)",
    HELP_GROUP_MODEL, HELP_CLI | HELP_TUI },
  { "-t, --timeout <sec>", "Per-command timeout; 0 is unlimited",
    HELP_GROUP_MODEL, HELP_CLI | HELP_TUI },
  { "-e, -exec <prompt>", "Run one non-empty one-shot prompt",
    HELP_GROUP_MODEL, HELP_CLI },
  { "--btw <question>", "Ask the model one side question and exit",
    HELP_GROUP_MODEL, HELP_CLI },
  { "--quiet", "Fold AI command and tool output on screen (same as /quiet)",
    HELP_GROUP_MODEL, HELP_CLI | HELP_TUI },
  { "--ui", "Use the line-oriented UI protocol",
    HELP_GROUP_MODEL, HELP_CLI },
  { "--init-config", "Write a ~/.ai/settings.json template and exit",
    HELP_GROUP_MAINTENANCE, HELP_CLI | HELP_TUI },
  { "--clean", "Remove stored job logs and exit",
    HELP_GROUP_MAINTENANCE, HELP_CLI | HELP_TUI },
  { "--list", "List saved sessions, newest first, and exit",
    HELP_GROUP_MAINTENANCE, HELP_CLI | HELP_TUI },
  { "--prune <days>", "Remove saved sessions older than <days> (e.g. 30d) and exit",
    HELP_GROUP_MAINTENANCE, HELP_CLI | HELP_TUI },
  { "--help", "Show this help",
    HELP_GROUP_MAINTENANCE, HELP_CLI | HELP_TUI },
  { "--version", "Show version information",
    HELP_GROUP_MAINTENANCE, HELP_CLI | HELP_TUI }
};

static const char *const group_names[HELP_GROUP_COUNT] = {
  "Workspace & Permissions",
  "Session & Context",
  "Model & Execution",
  "Maintenance & Info"
};

/* One option line: the flag column, then the description. A description
   too long for one line continues after an embedded newline, and each
   continuation line indents to the description column so a long entry
   wraps inside the flag gutter instead of stretching one printed line
   past the terminal width. */
static void
print_option (FILE *stream, const HelpOption *option)
{
  const char *desc = option->desc;
  const char *newline;

  fprintf (stream, "%-24s", option->flags);
  while ((newline = strchr (desc, '\n')) != NULL)
    {
      fprintf (stream, "%.*s\n%-24s", (int) (newline - desc), desc, "");
      desc = newline + 1;
    }
  fprintf (stream, "%s\n", desc);
}

/* The groups are contiguous in the table, so a group change emits its
   header; the newline before each header separates the first one from
   the usage lines the caller already printed. */
void
print_common_options (FILE *stream, int surface)
{
  size_t count = sizeof (help_options) / sizeof (help_options[0]);
  HelpGroup group = HELP_GROUP_COUNT;
  size_t i;

  for (i = 0; i < count; i++)
    {
      const HelpOption *option = &help_options[i];

      if (!(option->surfaces & surface))
        continue;
      if (option->group != group)
        {
          group = option->group;
          fprintf (stream, "\n%s:\n", group_names[group]);
        }
      print_option (stream, option);
    }
}

void
print_env_help (FILE *stream)
{
  fprintf (stream, "\n"
                  "Environment configures AI_API_URL, AI_MODEL, AI_API_KEY or\n"
                  "OPENAI_API_KEY, AI_TIMEOUT_SECONDS, AI_COMMAND_TIMEOUT_SECONDS and\n"
                  "AI_THINKING. AI_TOOL_ROUNDS and AI_WRAPUP_ROUNDS are also\n"
                  "supported; AI_WRAPUP_ROUNDS sets the wrap-up grace requests\n"
                  "past the round budget (0 keeps just the toolless final\n"
                  "reply), and /wrapup flips it live between prompts. Set\n"
                  "AI_STREAM=0 to buffer responses instead of streaming them,\n"
                  "AI_LANDLOCK=0 to drop the OS-level workspace sandbox, AI_PAGER\n"
                  "to hand the viewer's file to that command instead of the\n"
                  "built-in pager, AI_SEARCH_ENGINE=external to search with the\n"
                  "host's rg and fd, and NO_COLOR to disable styling. The AI_\n"
                  "keys above also live in ~/.ai/settings.json.\n");
}

void
print_cli_help (FILE *stream)
{
  fprintf (stream, "Usage: ai [options]\n");
  print_common_options (stream, HELP_CLI);
  fprintf (stream, "\n"
                   "Exit status:\n"
                   "0                       success\n"
                   "1                       runtime, API, or file error\n"
                   "2                       usage error\n"
                   "124                     API or command timeout\n"
                   "130                     cancelled by SIGINT\n"
                   "\n"
                   "Subcommands:\n"
                   "tui                     launch the terminal user interface\n"
                   "editor                  launch the standalone multiline editor\n"
                   "viewer                  page a file read-only\n"
                   "grep                    search file contents with the built-in engine\n"
                   "find                    find paths by glob with the built-in engine\n");
  print_env_help (stream);
}

void
print_tui_help (FILE *stream)
{
  fprintf (stream, "Usage: ai tui [options]\n");
  print_common_options (stream, HELP_TUI);
  fprintf (stream, "\n"
                   "Keys:\n"
                   "F1 or Ctrl+C            quit when pressed twice\n"
                   "C-Q                     quit immediately\n"
                   "F2/F3                   maximize pane 1/2\n"
                   "Tab                     switch pane, swap max\n"
                   "F5                      reset panes to split\n"
                   "F6                      view focused pane in pager\n"
                   "PgUp/PgDn               scroll\n"
                   "C-A/E/B/F/D/K/U/W       edit\n"
                   "C-P/N                   move lines\n"
                   "arrows, Home/End        move like C-P/N, C-B/F, C-A/E\n"
                   "C-J                     newline\n"
                   "Enter                   submit\n");
  print_env_help (stream);
}
