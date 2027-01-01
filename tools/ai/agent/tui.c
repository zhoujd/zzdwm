/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _XOPEN_SOURCE 600

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <ncurses.h>

#include "def.h"
#include "utf.h"
#include "config.h"
#include "editor.h"
#include "execpath.h"
#include "help.h"
#include "jobs.h"
#include "session.h"
#include "style.h"
#include "version.h"

/* Not MAX_INPUT: linux/limits.h (through jobs.h's limits.h) already
   names the kernel type-ahead buffer that way. */
#define MAX_INPUT_TEXT 8192
#define MAX_LINE 4096
#define MAX_PANE_LINES 2048
#define MAX_SESSION_NAME 128
#define VERSION "1.0"
#define TOP_HEIGHT 7
#define BOTTOM_HEIGHT 5
#define MIN_TERMINAL_HEIGHT 18
#define MIN_TERMINAL_WIDTH 60

typedef enum
{
  PANE_THOUGHTS,
  PANE_COMMANDS,
  PANE_COUNT
} PaneId;

typedef enum
{
  PANE_LAYOUT_NORMAL,
  PANE_LAYOUT_EQUAL,
  PANE_LAYOUT_MAX_THOUGHTS,
  PANE_LAYOUT_MAX_COMMANDS
} PaneLayout;

typedef enum
{
  INPUT_MULTILINE,
  INPUT_SINGLE_LINE
} InputMode;

typedef struct
{
  WINDOW *border;
  WINDOW *pad;
  int line_count;
  int view_offset;
} Pane;

typedef struct
{
  EditorBuffer editor;
  unsigned char pending[UTFmax];
  size_t pending_length;
} InputBuffer;

static Pane panes[PANE_COUNT];
static WINDOW *input_window;
static int live_steering_active;
static int ai_request_active;
static time_t ai_request_started;
/* The round/wrap-up segment each request's banner carries — ", round
   3/128, wrapup 3/16 n2", empty when no round is in flight yet —
   captured verbatim so the working status composes the same text the
   plain-terminal heartbeat shows. */
static char ai_round_progress[64];
/* The backend's network-retry notice ([reconnecting ...) raises this and
   [AI reconnected] — or the request's own end — lowers it, so while the
   endpoint itself is down the border names the wait "reconnecting": the
   model is not the thing being waited on. */
static int ai_reconnecting;
/* The second of the first F1 or Ctrl+C; 0 while no pair is pending. It
   drives both the quit window and the hint the input title shows meanwhile. */
static time_t quit_press_time;
/* The backend's [jobs] line names the elapsed only as of its printing;
   the border keeps counting from the second the line arrived, so
   "longest 0s" does not sit frozen while a job runs. The line is split
   around the seconds for that: prefix through "longest ", the tail from
   "s) " on. */
static char jobs_status_prefix[72];
static char jobs_status_suffix[8];
/* The input editor's buffer, promoted to file scope so the pager helper
   (dump_pane_to_pager) can redraw the input line after repainting the
   layout without plumbing a parameter through every caller. */
static InputBuffer input = { { NULL, 0, 0, 0 }, { 0 }, 0 };
static long jobs_longest_at_line = -1;
static time_t jobs_line_time;
/* The last landed patch, parsed out of the backend's [patch applied]
   line: the added/removed counts and how many files it touched. The
   count grows as a patch spans more files but the segment never does —
   file names, deep or many, would shove the base status off the border.
   The segment stays until the next patch replaces it — or an undo
   clears it, since the border would then advertise a patch that no
   longer landed. */
static long patch_file_count;
static long patch_added;
static long patch_removed;
static int terminal_height;
static int terminal_width;
static volatile sig_atomic_t interrupted;
static pid_t agent_pid;
static PaneId output_mode = PANE_THOUGHTS;
/* The latest task state replaces its predecessor in the thoughts pane;
   these track where the recorded block starts and how many pad rows it
   spans. */
static int state_capture;
static int state_start;
static int state_rows;
static PaneId selected_pane = PANE_THOUGHTS;
static PaneLayout pane_layout = PANE_LAYOUT_EQUAL;
/* The line currently streaming from the agent is painted into its pane as it
   grows so response text appears mid-line; the paint is replaced on every
   chunk and erased once the finished line reaches display_agent_line. */
static int partial_row;      /* first pad row the paint occupies */
static int partial_rows;     /* pad rows the paint currently spans */
static int partial_pane = -1; /* pane holding the paint; -1 when there is none */
static int partial_in_state;  /* the paint sits inside the task-state block */
/* The backend's [You] turn prompt was written into the pane as the
   end-of-response cue; the submit echo then adds only its text beneath it,
   instead of a second [You] row. */
static int prompt_cue_pending;
/* The startup prompt already passed. It ends no response and follows the
   banner immediately, so a cue row there would push the model/timeout line
   out of the pane's visible tail on short terminals; later prompts cue. */
static int prompt_cue_past_startup;
static InputMode input_mode = INPUT_MULTILINE;
static int full_access;
/* --quiet, forwarded verbatim: the backend owns the fold, and hiding
   command output means the same thing here as in the plain terminal. */
static int quiet_flag;
/* --no-ask, forwarded verbatim like --quiet: the backend owns the
   ask_user tool and the /ask toggle, and this flag locks it off. */
static int no_ask_flag;
/* --no-agents, forwarded verbatim too: the backend pins the
   workspace-root AGENTS.md into the conversation, and this keeps it
   out. */
static int no_agents_flag;
static const char *workspace_directory;
/* --add-dir <dir>, forwarded verbatim in command-line order: the backend
   realpaths each grant against the launch directory and refuses what
   does not resolve, so the TUI only counts and bounds. */
static const char *add_dir_paths[MAX_ADD_DIRECTORIES];
static int add_dir_count;
static const char *model_override;
static const char *timeout_override;
/* --think <level>, forwarded verbatim: the backend owns validation, so
   the TUI does not second-guess the level here. */
static const char *think_override;
static int session_continue;
static const char *session_resume_path;
/* -S <name>, forwarded verbatim: the backend owns the transcript; the TUI
   only validates early so a bad name cannot kill the backend silently. */
static char requested_session_name[MAX_SESSION_NAME];
static const char *attachment_paths[MAX_ATTACHMENTS];
static int attachment_count;
/* -l/--load <file>, forwarded verbatim: the backend evaluates the file
   at startup, relative to the -C workspace it enters. */
static const char *load_paths[MAX_LISP_LOADS];
static int load_count;
static int semantic_colors;
/* --list/--prune, terminal verbs like --clean: parsed here to reject
   the same combinations the backend rejects, then run against the
   workspace's session store before any screen or backend exists. */
static int session_verb; /* 0 none, 1 --list, 2 --prune */
static long prune_days;

static void handle_agent_prompt (const char *line);

static void
initialize_styling (void)
{
  if (getenv ("NO_COLOR") != NULL || !has_colors ())
    return;
  if (start_color () == ERR)
    return;
  use_default_colors ();
  semantic_colors = init_pair (1, COLOR_CYAN, -1) != ERR && init_pair (3, COLOR_GREEN, -1) != ERR
                    && init_pair (4, COLOR_MAGENTA, -1) != ERR && init_pair (5, COLOR_RED, -1) != ERR;
}

static chtype
line_style (const char *line)
{
  if (!semantic_colors)
    return line_style_class (line) == LINE_STYLE_ERROR ? A_BOLD : 0;
  switch (line_style_class (line))
    {
    case LINE_STYLE_ERROR:
      return COLOR_PAIR (5) | A_BOLD;
    case LINE_STYLE_AI:
      return COLOR_PAIR (1) | A_BOLD;
    case LINE_STYLE_USER:
      return COLOR_PAIR (3) | A_BOLD;
    case LINE_STYLE_STATUS:
      return COLOR_PAIR (4) | A_BOLD;
    default:
      return 0;
    }
}

/* Byte length of the leading label that carries the line's style. A
   bracketed marker colors just its label — "[AI requests command]:" —
   so the payload after it and the rows it wraps onto stay plain; a line
   without a bracketed marker (an error line) styles its whole text. */
static size_t
line_style_span (const char *text)
{
  const char *close;

  if (text[0] != '[')
    return strlen (text);
  close = strchr (text, ']');
  if (close == NULL)
    return strlen (text);
  if (close[1] == ':')
    return (size_t)(close - text) + 2;
  return (size_t)(close - text) + 1;
}

static void
content_pane_geometry (PaneId pane_id, int *start_y, int *height)
{
  int content_height = terminal_height - BOTTOM_HEIGHT;

  if (pane_layout == PANE_LAYOUT_EQUAL)
    {
      int thoughts_height = content_height / 2;

      if (pane_id == PANE_THOUGHTS)
        {
          *start_y = 0;
          *height = thoughts_height;
        }
      else
        {
          *start_y = thoughts_height;
          *height = content_height - thoughts_height;
        }
      return;
    }
  if (pane_layout == PANE_LAYOUT_MAX_THOUGHTS || pane_layout == PANE_LAYOUT_MAX_COMMANDS)
    {
      int maximize_thoughts = pane_layout == PANE_LAYOUT_MAX_THOUGHTS;

      *start_y = 0;
      *height = pane_id == (maximize_thoughts ? PANE_THOUGHTS : PANE_COMMANDS) ? content_height : 0;
      return;
    }
  if (pane_id == PANE_THOUGHTS)
    {
      *start_y = 0;
      *height = TOP_HEIGHT;
    }
  else
    {
      *start_y = TOP_HEIGHT;
      *height = content_height - TOP_HEIGHT;
    }
}

static void
on_signal (int signal_number)
{
  (void)signal_number;
  interrupted = 1;
  if (agent_pid > 0)
    kill (agent_pid, SIGINT);
}

/* The text lives in help.c, shared with the CLI so the two surfaces
   cannot drift apart. */
static void
usage (FILE *stream)
{
  print_tui_help (stream);
}

/* Mirror of the backend's rule: the name becomes a filename in the
   store, so it must be a plain name with no separators or directory
   aliases. */
static int
valid_session_name (const char *name)
{
  size_t length = strlen (name);

  if (length == 0 || length >= MAX_SESSION_NAME)
    return 0;
  if (strchr (name, '/') != NULL || strcmp (name, ".") == 0 || strcmp (name, "..") == 0)
    return 0;
  return 1;
}

/* Mirror of the backend's parse_prune_days: a whole number of days with
   an optional trailing d, floored at one day so no horizon can sweep
   every session, and capped where days * 86400 still fits time_t. */
static int
parse_prune_days (const char *text, long *days)
{
  char *end;
  long value;

  value = strtol (text, &end, 10);
  if (end == text)
    return -1;
  if (*end == 'd')
    end++;
  if (*end != 0 || value < 1 || value > 1000000)
    return -1;
  *days = value;
  return 0;
}

/* --list and --prune read the session store derived from the workspace,
   so the verb enters it the way the backend's enter_workspace does
   before scanning; the resolved-directory error messages match so both
   entry points read the same. */
static int
enter_workspace_for_verb (void)
{
  char resolved[PATH_MAX];

  if (workspace_directory == NULL)
    return 0;
  if (realpath (workspace_directory, resolved) == NULL)
    {
      fprintf (stderr, "error: cannot resolve workspace directory: %s\n", strerror (errno));
      return -1;
    }
  if (chdir (resolved) < 0)
    {
      fprintf (stderr, "error: cannot enter %s: %s\n", workspace_directory, strerror (errno));
      return -1;
    }
  return 0;
}

static int
parse_arguments (int argc, char **argv)
{
  int index;

  for (index = 1; index < argc; index++)
    {
      if (strcmp (argv[index], "--full-access") == 0)
        full_access = 1;
      else if (strcmp (argv[index], "--quiet") == 0)
        quiet_flag = 1;
      else if (strcmp (argv[index], "--no-ask") == 0)
        no_ask_flag = 1;
      else if (strcmp (argv[index], "--no-agents") == 0)
        no_agents_flag = 1;
      else if (strcmp (argv[index], "-S") == 0 || strcmp (argv[index], "--session") == 0)
        {
          if (++index >= argc || argv[index][0] == 0)
            {
              fprintf (stderr, "error: -S requires a session name\n");
              return -1;
            }
          if (requested_session_name[0] != 0)
            {
              fprintf (stderr, "error: -S may only be supplied once\n");
              return -1;
            }
          if (session_resume_path != NULL)
            {
              fprintf (stderr, "error: -S excludes --resume; the path already names a session\n");
              return -1;
            }
          if (!valid_session_name (argv[index]))
            {
              fprintf (stderr, "error: -S session name must be a plain filename part of 1 to %d bytes\n",
                       MAX_SESSION_NAME);
              return -1;
            }
          snprintf (requested_session_name, sizeof (requested_session_name), "%s", argv[index]);
        }
      else if (strcmp (argv[index], "--continue") == 0)
        {
          if (session_continue || session_resume_path != NULL)
            {
              fprintf (stderr, "error: --continue may only be supplied once and excludes --resume\n");
              return -1;
            }
          session_continue = 1;
        }
      else if (strcmp (argv[index], "--resume") == 0)
        {
          if (++index >= argc || argv[index][0] == 0)
            {
              fprintf (stderr, "error: --resume requires a session file\n");
              return -1;
            }
          if (session_resume_path != NULL || session_continue)
            {
              fprintf (stderr, "error: --resume may only be supplied once and excludes --continue\n");
              return -1;
            }
          if (requested_session_name[0] != 0)
            {
              fprintf (stderr, "error: --resume excludes -S; the path already names a session\n");
              return -1;
            }
          session_resume_path = argv[index];
        }
      else if (strcmp (argv[index], "-C") == 0 || strcmp (argv[index], "--cwd") == 0)
        {
          if (++index >= argc || argv[index][0] == 0)
            {
              fprintf (stderr, "error: -C requires a directory\n");
              return -1;
            }
          if (workspace_directory != NULL)
            {
              fprintf (stderr, "error: -C may only be supplied once\n");
              return -1;
            }
          workspace_directory = argv[index];
        }
      else if (strcmp (argv[index], "--add-dir") == 0)
        {
          if (++index >= argc || argv[index][0] == 0)
            {
              fprintf (stderr, "error: --add-dir requires a directory\n");
              return -1;
            }
          if (add_dir_count == MAX_ADD_DIRECTORIES)
            {
              fprintf (stderr, "error: at most %d extra directories may be granted\n", MAX_ADD_DIRECTORIES);
              return -1;
            }
          if (strlen (argv[index]) >= MAX_PATH)
            {
              fprintf (stderr, "error: --add-dir path must be shorter than %d bytes\n", MAX_PATH);
              return -1;
            }
          add_dir_paths[add_dir_count++] = argv[index];
        }
      else if (strcmp (argv[index], "-f") == 0)
        {
          if (++index >= argc || argv[index][0] == 0)
            {
              fprintf (stderr, "error: -f requires a file path\n");
              return -1;
            }
          if (attachment_count == MAX_ATTACHMENTS)
            {
              fprintf (stderr, "error: at most %d files may be attached\n", MAX_ATTACHMENTS);
              return -1;
            }
          attachment_paths[attachment_count++] = argv[index];
        }
      else if (strcmp (argv[index], "-l") == 0 || strcmp (argv[index], "--load") == 0)
        {
          /* Mirror of the backend's rule: plain paths under MAX_PATH, up
             to the load budget; existence stays the backend's to check,
             since a relative path resolves inside the -C workspace. */
          if (++index >= argc || argv[index][0] == 0)
            {
              fprintf (stderr, "error: --load requires a Lisp file path\n");
              return -1;
            }
          if (load_count == MAX_LISP_LOADS)
            {
              fprintf (stderr, "error: at most %d files may be loaded\n", MAX_LISP_LOADS);
              return -1;
            }
          if (strlen (argv[index]) >= MAX_PATH)
            {
              fprintf (stderr, "error: --load path must be shorter than %d bytes\n", MAX_PATH);
              return -1;
            }
          load_paths[load_count++] = argv[index];
        }
      else if (strcmp (argv[index], "-m") == 0 || strcmp (argv[index], "--model") == 0)
        {
          if (++index >= argc || argv[index][0] == 0)
            {
              fprintf (stderr, "error: -m requires a model name\n");
              return -1;
            }
          if (strlen (argv[index]) >= MAX_MODEL)
            {
              fprintf (stderr, "error: -m model name must be shorter than %d bytes\n", MAX_MODEL);
              return -1;
            }
          model_override = argv[index];
        }
      else if (strcmp (argv[index], "-t") == 0 || strcmp (argv[index], "--timeout") == 0)
        {
          if (++index >= argc || argv[index][0] == 0)
            {
              fprintf (stderr, "error: -t requires a timeout in seconds\n");
              return -1;
            }
          if (timeout_override != NULL)
            {
              fprintf (stderr, "error: -t may only be supplied once\n");
              return -1;
            }
          timeout_override = argv[index];
        }
      else if (strcmp (argv[index], "--think") == 0)
        {
          if (++index >= argc || argv[index][0] == 0)
            {
              fprintf (stderr, "error: --think requires a level\n");
              return -1;
            }
          if (think_override != NULL)
            {
              fprintf (stderr, "error: --think may only be supplied once\n");
              return -1;
            }
          think_override = argv[index];
        }
      else if (strcmp (argv[index], "--list") == 0)
        {
          if (session_verb != 0)
            {
              fprintf (stderr, "error: --list may only be supplied once and excludes --prune\n");
              return -1;
            }
          session_verb = 1;
        }
      else if (strcmp (argv[index], "--prune") == 0)
        {
          if (++index >= argc || argv[index][0] == 0)
            {
              fprintf (stderr, "error: --prune requires a number of days, e.g. --prune 30d\n");
              return -1;
            }
          if (session_verb != 0)
            {
              fprintf (stderr, "error: --prune may only be supplied once and excludes --list\n");
              return -1;
            }
          if (parse_prune_days (argv[index], &prune_days) < 0)
            {
              fprintf (stderr, "error: --prune requires a number of days, e.g. --prune 30d\n");
              return -1;
            }
          session_verb = 2;
        }
      else if (strcmp (argv[index], "--help") == 0)
        {
          usage (stdout);
          exit (0);
        }
      else if (strcmp (argv[index], "--version") == 0)
        {
          printf ("ai tui %s %s %s\n"
                  "Copyright (C) 2026 The ai Contributors\n"
                  "License GPLv3+: GNU GPL version 3 or later <https://gnu.org/licenses/gpl.html>\n"
                  "This is free software: you are free to change and redistribute it.\n"
                  "There is NO WARRANTY, to the extent permitted by law.\n",
                  VERSION, BUILD_DATE, BUILD_REVISION);
          exit (0);
        }
      else if (strcmp (argv[index], "--init-config") == 0)
        {
          if (config_init () < 0)
            exit (1);
          exit (0);
        }
      else if (strcmp (argv[index], "--clean") == 0)
        {
          jobs_clean_logs ();
          exit (0);
        }
      else
        {
          usage (stderr);
          return -1;
        }
    }
  /* Mirror of the backend's rule, whatever the argument order: a session
     named, continued, or resumed alongside a verb would describe a run
     the verb never starts. */
  if (session_verb != 0
      && (requested_session_name[0] != 0 || session_continue || session_resume_path != NULL))
    {
      fprintf (stderr, "error: %s stands alone; it excludes -S, --continue, and --resume\n",
               session_verb == 1 ? "--list" : "--prune");
      return -1;
    }
  return 0;
}

static void
destroy_layout (void)
{
  size_t index;

  for (index = 0; index < PANE_COUNT; index++)
    {
      if (panes[index].border != NULL)
        delwin (panes[index].border);
      panes[index].border = NULL;
    }
  if (input_window != NULL)
    delwin (input_window);
  input_window = NULL;
}

static void
destroy_panes (void)
{
  size_t index;

  for (index = 0; index < PANE_COUNT; index++)
    {
      if (panes[index].pad != NULL)
        delwin (panes[index].pad);
      panes[index].pad = NULL;
    }
}

/* Seconds since the request began, floored at zero. */
static long
working_wait (void)
{
  long waited = ai_request_active ? (long)(time (NULL) - ai_request_started) : 0;

  return waited < 0 ? 0 : waited;
}

/* The working status with the elapsed wait and the banner's round
   progress folded in: the reasoning phase of a stream emits deltas the
   scanner discards, so "how long has it been quiet" and "which round is
   in flight" are the facts the border can surface. A reconnecting wait
   says so: the endpoint, not the model, holds it up. */
static const char *
working_status (char *buffer, size_t capacity)
{
  snprintf (buffer, capacity, ai_reconnecting ? " AI is reconnecting (%lds%s) " : " AI is working (%lds%s) ",
            working_wait (), ai_round_progress);
  return buffer;
}

/* The jobs half of the same border: the counts exactly as the backend
   printed them, with the elapsed extended to now. */
static const char *
jobs_status_text (char *buffer, size_t capacity)
{
  long elapsed;

  if (jobs_longest_at_line < 0)
    {
      snprintf (buffer, capacity, "%s", jobs_status_prefix);
      return buffer;
    }
  elapsed = jobs_longest_at_line + (long)(time (NULL) - jobs_line_time);
  snprintf (buffer, capacity, "%s%ld%s", jobs_status_prefix, elapsed < 0 ? 0 : elapsed,
            jobs_status_suffix);
  return buffer;
}

/* The working wait and the jobs elapsed live on the commands pane's border
   — except while F2 maximizes the thoughts pane and hides the commands one,
   when the thoughts border carries those facts instead. Every status change
   and the aging tick redraw this pane. */
static PaneId
status_border_pane (void)
{
  return pane_layout == PANE_LAYOUT_MAX_THOUGHTS ? PANE_THOUGHTS : PANE_COMMANDS;
}

static void
draw_pane_status (PaneId pane_id, WINDOW *border, int height, int width)
{
  char working[96];
  char jobs[128];
  char steering[128];
  char composed[224];
  const char *status;
  int column;

  if (pane_id == PANE_THOUGHTS && live_steering_active && pane_layout == PANE_LAYOUT_MAX_THOUGHTS
      && ai_request_active)
    {
      /* Every TUI request opens live steering alongside it, so while F2
         maximizes the thoughts pane the wait the hidden commands border
         carried joins the steering notice on this one border. */
      snprintf (steering, sizeof (steering),
                ai_reconnecting ? " Live steering - AI is reconnecting (%lds%s) "
                                : " Live steering - AI is working (%lds%s) ",
                working_wait (), ai_round_progress);
      status = steering;
    }
  else if (pane_id == PANE_THOUGHTS && live_steering_active)
    status = " Live steering ";
  else if (pane_id == PANE_THOUGHTS && pane_layout == PANE_LAYOUT_MAX_THOUGHTS)
    /* The commands pane is hidden, so the facts its border carried — the
       wait while a request runs, the jobs elapsed — move here. */
    status = ai_request_active ? working_status (working, sizeof (working))
                               : jobs_status_text (jobs, sizeof (jobs));
  else if (pane_id == PANE_COMMANDS)
    status = ai_request_active ? working_status (working, sizeof (working))
                               : jobs_status_text (jobs, sizeof (jobs));
  else
    status = "";
  /* The last landed patch rides the same border the wait and the jobs
     counts do — the commands one, or the thoughts one while F2 hides it
     — until the next patch replaces it or an undo clears it. It joins
     with the same " - " separator the steering notice uses; the base's
     trailing space is consumed so the line reads single-spaced, and an
     empty base gets the patch alone. */
  if (patch_file_count > 0 && pane_id == status_border_pane ())
    {
      int base_length = (int)strlen (status);

      if (base_length > 0)
        snprintf (composed, sizeof (composed), "%.*s - Patch (+%ld -%ld %ld file%s) ",
                  base_length - (status[base_length - 1] == ' '), status, patch_added,
                  patch_removed, patch_file_count, patch_file_count == 1 ? "" : "s");
      else
        snprintf (composed, sizeof (composed), " Patch (+%ld -%ld %ld file%s) ", patch_added,
                  patch_removed, patch_file_count, patch_file_count == 1 ? "" : "s");
      status = composed;
    }
  column = width - (int)strlen (status) - 2;

  if (column < 3)
    return;
  mvwprintw (border, height - 1, column, "%s", status);
}

static const char *
input_title (void)
{
  if (quit_press_time != 0)
    return input_mode == INPUT_MULTILINE ? " Prompt (F1/C-C again within 2s quits) "
                                         : " Decision (F1/C-C again within 2s quits) ";
  return input_mode == INPUT_MULTILINE ? " Prompt (C-J newline, RET submit) "
                                       : " Decision (RET submit) ";
}

static void
redraw_input_title (void)
{
  int row;
  int column;

  if (input_window == NULL)
    return;
  getyx (input_window, row, column);
  mvwhline (input_window, 0, 1, ACS_HLINE, terminal_width - 2);
  mvwaddstr (input_window, 0, 2, input_title ());
  wmove (input_window, row, column);
  wrefresh (input_window);
}

static void
set_input_mode (InputMode mode)
{
  if (input_mode == mode)
    return;
  input_mode = mode;
  redraw_input_title ();
}

static int
visible_pane_start (const Pane *pane, int pane_height)
{
  int visible_start;

  if (pane->line_count > pane_height)
    visible_start = pane->line_count - pane_height - pane->view_offset;
  else
    visible_start = 0;
  return visible_start < 0 ? 0 : visible_start;
}

static void
create_pane (PaneId pane_id, int height, int start_y, const char *title)
{
  Pane *pane = &panes[pane_id];
  const char *marker = pane_id == selected_pane ? " [*]" : "";

  if (height <= 0)
    return;
  pane->border = newwin (height, terminal_width, start_y, 0);
  if (pane->pad == NULL)
    {
      pane->pad = newpad (MAX_PANE_LINES, terminal_width - 2);
      pane->line_count = 0;
      pane->view_offset = 0;
      scrollok (pane->pad, TRUE);
      idlok (pane->pad, TRUE);
      wsetscrreg (pane->pad, 0, MAX_PANE_LINES - 1);
    }
  leaveok (pane->border, TRUE);
  leaveok (pane->pad, TRUE);
  box (pane->border, 0, 0);
  mvwprintw (pane->border, 0, 2, " %s%s ", title, marker);
  draw_pane_status (pane_id, pane->border, height, terminal_width);
  /* box() redraws the whole edge, erasing any scroll offset printed on
     it; a pane that is scrolled re-prints its offset so the indicator
     survives border refreshes. */
  if (pane->view_offset != 0)
    mvwprintw (pane->border, 0, terminal_width - 12, " %5d ", pane->view_offset);
  wnoutrefresh (pane->border);
  prefresh (pane->pad, visible_pane_start (pane, height - 2), 0, start_y + 1, 1,
            start_y + height - 2, terminal_width - 2);
}

static void
redraw_pane_border (PaneId pane_id)
{
  int start_y;
  int height;
  const char *title = pane_id == PANE_THOUGHTS ? "User & AI Thoughts" : "AI Command Status";

  content_pane_geometry (pane_id, &start_y, &height);
  if (panes[pane_id].border == NULL)
    return;
  redrawwin (panes[pane_id].border);
  box (panes[pane_id].border, 0, 0);
  mvwprintw (panes[pane_id].border, 0, 2, " %s%s ", title, selected_pane == pane_id ? " [*]" : "");
  draw_pane_status (pane_id, panes[pane_id].border, height, terminal_width);
  /* box() redraws the whole edge, erasing any scroll offset printed on
     it; a pane that is scrolled re-prints its offset so the indicator
     survives border refreshes. */
  if (panes[pane_id].view_offset != 0)
    mvwprintw (panes[pane_id].border, 0, terminal_width - 12, " %5d ",
               panes[pane_id].view_offset);
  wnoutrefresh (panes[pane_id].border);
  prefresh (panes[pane_id].pad, visible_pane_start (&panes[pane_id], height - 2), 0, start_y + 1, 1,
            start_y + height - 2, terminal_width - 2);
  touchwin (input_window);
  wrefresh (input_window);
}

static void
set_pane_status (PaneId pane_id, int active)
{
  int *state = pane_id == PANE_THOUGHTS ? &live_steering_active : &ai_request_active;

  if (*state == active)
    return;
  *state = active;
  /* A request transition redraws whichever border carries the fact: the
     commands one, or the thoughts one while F2 hides it. */
  redraw_pane_border (pane_id == PANE_COMMANDS ? status_border_pane () : pane_id);
}

/* The reconnect flag rides the same border the working wait does, and a
   transition redraws it so the wording flips without waiting for the
   aging tick. */
static void
set_reconnecting_status (int active)
{
  if (ai_reconnecting == active)
    return;
  ai_reconnecting = active;
  redraw_pane_border (status_border_pane ());
}

/* The [jobs] marker only feeds the status line; the pane keeps silent. */
static void
update_jobs_status (const char *text)
{
  const char *longest = strstr (text, "longest ");
  long seconds = 0;
  int consumed = 0;

  jobs_line_time = time (NULL);
  jobs_longest_at_line = -1;
  if (strcmp (text, "none") == 0)
    jobs_status_prefix[0] = 0;
  else if (longest != NULL && sscanf (longest, "longest %ld%n", &seconds, &consumed) == 1)
    {
      jobs_longest_at_line = seconds;
      snprintf (jobs_status_prefix, sizeof (jobs_status_prefix), " jobs: %.*slongest ",
                (int)(longest - text), text);
      snprintf (jobs_status_suffix, sizeof (jobs_status_suffix), "%s", longest + consumed);
    }
  else
    snprintf (jobs_status_prefix, sizeof (jobs_status_prefix), " jobs: %.60s ", text);
  redraw_pane_border (status_border_pane ());
}

/* The [patch applied] marker feeds the status border the way [jobs]
   does; the pane keeps the line itself. The border carries the touched
   file count, not the names. */
static void
update_patch_status (const char *line)
{
  const char *files;
  const char *detail;
  const char *next;
  const char *scan;
  long count = 1;
  int offset;

  if (sscanf (line, "[patch applied: %*[^+]+%ld -%ld lines] to %n", &patch_added,
              &patch_removed, &offset) != 2 || offset <= 0)
    return;
  files = line + offset;
  if (*files == 0)
    return;
  /* A single-file patch carries its hunk-range table on the same line,
     and its ", " separators would count as files; stop there. */
  detail = strstr (files, " (");
  scan = files;
  while ((next = strstr (scan, ", ")) != NULL && (detail == NULL || next < detail))
    {
      count++;
      scan = next + 1;
    }
  patch_file_count = count;
  redraw_pane_border (status_border_pane ());
}

/* An undo reverts what the border still advertises; drop the segment so
   it never counts a patch that no longer landed. */
static void
clear_patch_status (void)
{
  if (patch_file_count == 0)
    return;
  patch_file_count = 0;
  redraw_pane_border (status_border_pane ());
}

static void
render_pane (PaneId pane_id, int start_y, int height)
{
  Pane *pane = &panes[pane_id];
  int visible_start;

  if (height - 2 <= 0)
    return;
  visible_start = visible_pane_start (pane, height - 2);
  prefresh (pane->pad, visible_start, 0, start_y + 1, 1, start_y + height - 2, terminal_width - 2);
}

static void
refresh_content_panes (void)
{
  int thoughts_y;
  int thoughts_height;
  int commands_y;
  int commands_height;

  content_pane_geometry (PANE_THOUGHTS, &thoughts_y, &thoughts_height);
  content_pane_geometry (PANE_COMMANDS, &commands_y, &commands_height);
  render_pane (PANE_THOUGHTS, thoughts_y, thoughts_height);
  render_pane (PANE_COMMANDS, commands_y, commands_height);
  touchwin (input_window);
  wrefresh (input_window);
}

static void
redraw_layout (void)
{
  int thoughts_y;
  int thoughts_height;
  int commands_y;
  int commands_height;

  clear ();
  refresh ();
  destroy_layout ();
  content_pane_geometry (PANE_THOUGHTS, &thoughts_y, &thoughts_height);
  content_pane_geometry (PANE_COMMANDS, &commands_y, &commands_height);
  create_pane (PANE_THOUGHTS, thoughts_height, thoughts_y, "User & AI Thoughts");
  create_pane (PANE_COMMANDS, commands_height, commands_y, "AI Command Status");
  input_window = newwin (BOTTOM_HEIGHT, terminal_width, terminal_height - BOTTOM_HEIGHT, 0);
  leaveok (input_window, FALSE);
  scrollok (input_window, TRUE);
  idlok (input_window, TRUE);
  wsetscrreg (input_window, 0, BOTTOM_HEIGHT - 1);
  box (input_window, 0, 0);
  redraw_input_title ();
  keypad (input_window, TRUE);
  /* The window is recreated here, so the polling timeout must be reapplied
     or wgetch blocks and agent output stops rendering until a key arrives. */
  wtimeout (input_window, 100);
  wmove (input_window, 1, 1);
  touchwin (input_window);
  wrefresh (input_window);
}

static void
discard_partial_line (void)
{
  partial_rows = 0;
  partial_pane = -1;
  partial_in_state = 0;
}

static void
append_pane_line (PaneId pane_id, const char *text, size_t length, chtype style, size_t style_span)
{
  Pane *pane = &panes[pane_id];
  int row;

  if (pane->line_count >= MAX_PANE_LINES)
    {
      wscrl (pane->pad, 1);
      pane->line_count = MAX_PANE_LINES - 1;
      /* The scroll shifts every row up; keep the recorded task-state
         block covering the same text. */
      if (pane_id == PANE_THOUGHTS && state_rows > 0)
        {
          if (state_start > 0)
            state_start--;
          else
            state_rows--;
        }
      /* ...and the live paint covering the same text. A paint that has
         not placed a row yet still holds partial_row one past the last
         line, so the scroll making room for this append is the one that
         places the paint's first row: clamp instead of decrementing,
         or the paint computes zero rows and never erases. */
      if (partial_pane == (int)pane_id)
        {
          if (partial_row > pane->line_count)
            partial_row = pane->line_count;
          else if (partial_row > 0)
            partial_row--;
          else if (partial_rows > 0)
            {
              partial_rows--;
              if (partial_rows == 0)
                discard_partial_line ();
            }
        }
    }
  row = pane->line_count;
  /* A write that fills the pad's last row to its full width moves the
     cursor past the bottom-right corner; with scrollok set that wrap
     scrolls the pad implicitly — one scroll the line bookkeeping never
     sees, so the pane loses its top row and gains a blank above the
     newest line. Writes never scroll: leave scrollok off for them and
     on for the cap path's explicit wscrl above. */
  scrollok (pane->pad, FALSE);
  if (style != 0 && style_span > 0)
    {
      size_t styled = style_span < length ? style_span : length;

      wattr_on (pane->pad, style, NULL);
      mvwaddnstr (pane->pad, row, 0, text, (int)styled);
      wattr_off (pane->pad, style, NULL);
      if (styled < length)
        mvwaddnstr (pane->pad, row, (int)styled, text + styled, (int)(length - styled));
    }
  else
    mvwaddnstr (pane->pad, row, 0, text, (int)length);
  scrollok (pane->pad, TRUE);
  pane->line_count++;
}

static void
write_wrapped_span (PaneId pane_id, const char *text, size_t length)
{
  size_t width = (size_t)(terminal_width - 2);
  size_t start = 0;
  size_t used_width = 0;
  size_t rune_start = 0;
  /* The style covers the leading marker label only: the payload after
     it — the command text, the response body — reads as data, so it and
     its wrapped continuation rows stay plain instead of carrying the
     marker color across the wrap. */
  chtype style = line_style (text);
  size_t span = style == 0 ? 0 : line_style_span (text);

  while (start < length)
    {
      Rune rune;
      int rune_length = chartorune (&rune, (char *)text + start);
      int rune_width = runewidth (rune);
      if (used_width + (size_t)rune_width > width && start != rune_start)
        {
          append_pane_line (pane_id, text + rune_start, start - rune_start, style,
                            span > rune_start ? span - rune_start : 0);
          rune_start = start;
          used_width = 0;
        }
      used_width += (size_t)rune_width;
      start += (size_t)rune_length;
      if (rune_length <= 0)
        break;
    }
  append_pane_line (pane_id, text + rune_start, length - rune_start, style,
                    span > rune_start ? span - rune_start : 0);
}

static void
write_wrapped_line (PaneId pane_id, const char *text)
{
  write_wrapped_span (pane_id, text, strlen (text));
}

static void
write_multiline (PaneId pane_id, const char *text)
{
  size_t start = 0;
  size_t index;

  for (index = 0;; index++)
    {
      if (text[index] == '\n' || text[index] == 0)
        {
          /* An echoed submission can carry a logical line wider than the
             pane — the input window soft-wraps while typing, so a long
             prompt stays one line. Writing it as a single pad row paints
             rows the line bookkeeping never counts and the next pane
             write erases the tail; each segment wraps the same way
             streamed output does. */
          write_wrapped_span (pane_id, text + start, index - start);
          if (text[index] == 0)
            break;
          start = index + 1;
        }
    }
  panes[pane_id].view_offset = 0;
}

static void
write_line (PaneId pane_id, const char *text)
{
  if (text[0] == 0)
    append_pane_line (pane_id, "", 0, 0, 0);
  else
    write_wrapped_line (pane_id, text);
  panes[pane_id].view_offset = 0;
}

/* Remove the live paint so the pane holds only finished lines again. */
static void
erase_partial_line (void)
{
  Pane *pane;
  int index;

  if (partial_rows <= 0)
    return;
  pane = &panes[partial_pane];
  wmove (pane->pad, partial_row, 0);
  for (index = 0; index < partial_rows; index++)
    wdeleteln (pane->pad);
  pane->line_count -= partial_rows;
  if (partial_in_state)
    state_rows -= partial_rows;
  discard_partial_line ();
}

/* Decision and question prompts ask a human, so their lines complete
   within a read or two and the finished line becomes a hint in the
   thoughts pane. A live fragment of one would flash raw prompt text
   into the content pane the marker before it selected; hold these
   partials back. */
static int
partial_is_prompt (const char *text)
{
  static const char *const prompts[] = {
    "[You]: ",
    "[...]: ",
    "[steer]: ",
    "[.....]: ",
    "[a]llow, [e]dit, [s]teer without running, [n]o, [t]rust, [f]orce, [q]uit: ",
    "[a]llow, [s]teer without applying, [n]o, [f]orce, [q]uit: ",
    "[a]llow, [s]teer without stopping, [n]o, [f]orce, [q]uit: ",
    "[edited command]: ",
    "[s]teer before next AI request, Enter to continue, q quit: ",
    "[answer]: ",
  };
  size_t length = strlen (text);
  size_t index;

  for (index = 0; index < sizeof (prompts) / sizeof (prompts[0]); index++)
    if (strlen (prompts[index]) >= length && strncmp (text, prompts[index], length) == 0)
      return 1;
  return 0;
}

/* Paint the still-incomplete line into the pane streamed text belongs to.
   Marker routing, prompts, and task-state replacement wait for the finished
   line, so they still run exactly once per line. */
static void
paint_partial_line (const char *text)
{
  PaneId pane_id = output_mode;

  erase_partial_line ();
  partial_pane = (int)pane_id;
  partial_in_state = pane_id == PANE_THOUGHTS && state_capture;
  partial_row = panes[pane_id].line_count;
  write_line (pane_id, text);
  partial_rows = panes[pane_id].line_count - partial_row;
  if (partial_in_state)
    state_rows += partial_rows;
}

static int
is_agent_prompt (const char *line)
{
  return strcmp (line, "[You]: ") == 0 || strcmp (line, "[...]: ") == 0 || strcmp (line, "[steer]: ") == 0
         || strcmp (line, "[.....]: ") == 0
         || strcmp (line, "[a]llow, [e]dit, [s]teer without running, [n]o, [t]rust, [f]orce, [q]uit: ") == 0
         || strcmp (line, "[a]llow, [s]teer without applying, [n]o, [f]orce, [q]uit: ") == 0
         || strcmp (line, "[a]llow, [s]teer without stopping, [n]o, [f]orce, [q]uit: ") == 0
         || strcmp (line, "[edited command]: ") == 0
         || strcmp (line, "[s]teer before next AI request, Enter to continue, q quit: ") == 0
         || strcmp (line, "[answer]: ") == 0;
}

static const char *
agent_prompt_hint (const char *line)
{
  if (strcmp (line, "[a]llow, [e]dit, [s]teer without running, [n]o, [t]rust, [f]orce, [q]uit: ") == 0)
    return "Command decision: a allow, e edit, s steer, n no, t trust, f force all, q quit";
  if (strcmp (line, "[a]llow, [s]teer without applying, [n]o, [f]orce, [q]uit: ") == 0)
    return "Patch decision: a allow, s steer, n no, f force all, q quit";
  if (strcmp (line, "[a]llow, [s]teer without stopping, [n]o, [f]orce, [q]uit: ") == 0)
    return "Jobs decision: a allow, s steer, n no, f force all, q quit";
  if (strcmp (line, "[edited command]: ") == 0)
    return "Edited command: enter the replacement command";
  if (strcmp (line, "[s]teer before next AI request, Enter to continue, q quit: ") == 0)
    return "Next request: s steer, Enter continue, q quit (after command output)";
  if (strcmp (line, "[answer]: ") == 0)
    return "Question: type your answer for the model, Enter to send";
  if (strcmp (line, "[live steering active]: type one line per direction") == 0)
    return "Live steering: type one line per direction";
  if (strcmp (line, "Multiline input ends with an empty line. /help shows commands.") == 0)
    return "Multiline: C-J newline, Enter submit. /help shows commands.";
  if (strcmp (line, "Steering ends with an empty line.") == 0)
    return "Steering: C-J newline, Enter submit";
  return NULL;
}

static void
drop_state_block (void)
{
  Pane *pane = &panes[PANE_THOUGHTS];
  int index;

  state_capture = 0;
  if (state_rows <= 0)
    return;
  wmove (pane->pad, state_start, 0);
  for (index = 0; index < state_rows; index++)
    wdeleteln (pane->pad);
  pane->line_count -= state_rows;
  pane->view_offset = 0;
  state_rows = 0;
  /* A live paint always sat inside the block it was captured under. */
  if (partial_in_state)
    discard_partial_line ();
}

static void
replace_state_block (const char *line)
{
  Pane *pane = &panes[PANE_THOUGHTS];

  drop_state_block ();
  if (strcmp (line, "[Task state cleared]") == 0)
    {
      write_line (PANE_THOUGHTS, line);
      return;
    }
  state_start = pane->line_count;
  write_line (PANE_THOUGHTS, line);
  state_rows = pane->line_count - state_start;
  state_capture = 1;
}

static void
display_agent_line (const char *line)
{
  const char *hint;
  int routed = 0;

  if (strncmp (line, "[Task state", 11) == 0)
    {
      output_mode = PANE_THOUGHTS;
      replace_state_block (line);
      return;
    }
  if (strcmp (line, "[context reset]") == 0)
    {
      output_mode = PANE_THOUGHTS;
      drop_state_block ();
      write_line (PANE_THOUGHTS, line);
      return;
    }
  if (strncmp (line, "[AI Response]", 13) == 0)
    {
      output_mode = PANE_THOUGHTS;
      routed = 1;
    }
  else if (strncmp (line, "[AI requests command]", 21) == 0 || strncmp (line, "[command]", 9) == 0
           || strncmp (line, "[command output]", 16) == 0 || strncmp (line, "Command output:", 15) == 0
           || strncmp (line, "[command output folded]", 23) == 0 || strncmp (line, "[task", 5) == 0
           || strncmp (line, "[subagent]", 10) == 0
           || strncmp (line, "[output folded", 14) == 0
           || strncmp (line, "[shell", 6) == 0
           || strncmp (line, "[AI starts job]", 15) == 0 || strncmp (line, "[AI stops job]", 14) == 0
           || strncmp (line, "[job ", 5) == 0
           || strncmp (line, "[command timed out after", 24) == 0 || strncmp (line, "[command completed]", 19) == 0
           || strncmp (line, "[AI reads file", 14) == 0 || strncmp (line, "[AI lists dir]", 14) == 0
           || strncmp (line, "[AI greps", 9) == 0 || strncmp (line, "[AI finds files", 15) == 0
           || strncmp (line, "[AI requests patch]", 19) == 0 || strncmp (line, "[file read", 10) == 0
           || strncmp (line, "[dir listing", 12) == 0 || strncmp (line, "[grep: ", 7) == 0
           || strncmp (line, "[find: ", 7) == 0 || strncmp (line, "[patch applied", 14) == 0
           || strncmp (line, "[AI memory tool]", 16) == 0
           || strncmp (line, "Patch blocked:", 14) == 0 || strncmp (line, "Patch rejected:", 15) == 0)
    {
      output_mode = PANE_COMMANDS;
      routed = 1;
    }
  else if (strncmp (line, "[wrap-up", 8) == 0 || strncmp (line, "[auto-steer", 11) == 0)
    {
      /* The round-budget ladder's notices are turn-level status — the
         advisory nudges and the grace's entry — and read in
         the thoughts pane's conversation flow, not among the tool
         output the commands pane collects. */
      output_mode = PANE_THOUGHTS;
      routed = 1;
    }
  else if (strncmp (line, "[You]", 5) == 0 || strncmp (line, "[live steering", 14) == 0
           || strncmp (line, "[a]llow", 7) == 0 || strncmp (line, "[edited command]", 16) == 0
           || strncmp (line, "[steer]", 7) == 0 || strncmp (line, "[s]teer", 7) == 0
           || strncmp (line, "[force mode", 11) == 0 || strncmp (line, "[quiet mode", 11) == 0
           || strncmp (line, "[undo", 5) == 0 || strncmp (line, "[trust", 6) == 0
           || strncmp (line, "[context", 8) == 0
           || strncmp (line, "[AI asks]", 9) == 0 || strncmp (line, "[ask", 4) == 0
           || strncmp (line, "[memory]", 8) == 0)
    {
      output_mode = PANE_THOUGHTS;
      routed = 1;
    }
  hint = agent_prompt_hint (line);
  if (routed || hint != NULL || is_agent_prompt (line) || strncmp (line, "[context]", 9) == 0
      || strncmp (line, "error:", 6) == 0 || strncmp (line, "Error:", 6) == 0)
    state_capture = 0;
  if (strncmp (line, "[jobs] ", 7) == 0)
    {
      state_capture = 0;
      update_jobs_status (line + 7);
      return;
    }
  if (strncmp (line, "[patch applied", 14) == 0)
    update_patch_status (line);
  else if (strncmp (line, "[undo] reverted", 15) == 0 || strncmp (line, "[undo] deleted", 14) == 0)
    clear_patch_status ();
  if (strncmp (line, "[AI request active", 18) == 0)
    {
      size_t length = strlen (line);

      state_capture = 0;
      set_input_mode (INPUT_MULTILINE);
      ai_request_started = time (NULL);
      /* The banner carries the round in flight when one is; capture its
         segment verbatim so the border composes the same text the
         plain-terminal heartbeat prints. A roundless banner (no round
         requested yet this process) leaves the segment empty. */
      if (length > 18 && line[length - 1] == ']')
        snprintf (ai_round_progress, sizeof (ai_round_progress), "%.*s", (int)(length - 19),
                  line + 18);
      else
        ai_round_progress[0] = 0;
      set_pane_status (PANE_COMMANDS, 1);
      return;
    }
  if (strcmp (line, "[AI request inactive]") == 0)
    {
      state_capture = 0;
      /* The request's end lowers the reconnect flag too: a final network
         failure never prints [AI reconnected], and neither does an
         interrupt mid-backoff. */
      set_reconnecting_status (0);
      ai_round_progress[0] = 0;
      set_pane_status (PANE_COMMANDS, 0);
      return;
    }
  if (strcmp (line, "[AI reconnected]") == 0)
    {
      state_capture = 0;
      set_reconnecting_status (0);
      return;
    }
  if (strncmp (line, "[reconnecting", 13) == 0)
    {
      /* The backend's network-retry notice: the border's wait naming
         flips to reconnecting until the connection lands or the request
         ends, while the notice line itself stays a thoughts row. */
      state_capture = 0;
      output_mode = PANE_THOUGHTS;
      set_reconnecting_status (1);
    }
  if (strcmp (line, "[live steering active]") == 0)
    {
      set_input_mode (INPUT_MULTILINE);
      set_pane_status (PANE_THOUGHTS, 1);
      return;
    }
  if (strcmp (line, "[live steering inactive]") == 0)
    {
      set_pane_status (PANE_THOUGHTS, 0);
      return;
    }
  /* The queue acknowledgment would land as the last thoughts row, reading
     as part of the command status window below, and it only repeats the
     [You] echo the TUI already wrote for the same submission. The dropped
     variant is not swallowed: it reports a lost direction. */
  if (strncmp (line, "[live steering queued]", 22) == 0)
    return;
  if (is_agent_prompt (line) || hint != NULL)
    {
      if (hint != NULL)
        write_line (PANE_THOUGHTS, hint);
      if (strcmp (line, "[You]: ") == 0)
        {
          if (prompt_cue_past_startup)
            {
              /* tty mode ends every response with this prompt; writing it
                 into the pane gives the TUI the same cue, so the last row
                 always says whose turn it is. */
              write_line (PANE_THOUGHTS, "[You]:");
              prompt_cue_pending = 1;
            }
          prompt_cue_past_startup = 1;
        }
      handle_agent_prompt (line);
      return;
    }
  if (state_capture)
    {
      int before = panes[PANE_THOUGHTS].line_count;

      write_line (PANE_THOUGHTS, line);
      state_rows += panes[PANE_THOUGHTS].line_count - before;
      return;
    }
  write_line (output_mode, line);
  handle_agent_prompt (line);
}

/* End byte of the soft-wrapped visual row that starts at `start`: the
   next newline, the end of the buffer, or the first rune that no longer
   fits the input window's text area. */
static size_t
input_row_end (const EditorBuffer *input, size_t start, size_t wrap_width)
{
  size_t end = start;
  size_t column = 0;

  while (end < input->length && input->text[end] != '\n')
    {
      Rune rune;
      int rune_length = chartorune (&rune, (char *)input->text + end);
      int rune_width = runewidth (rune);
      if (column + (size_t)rune_width > wrap_width)
        break;
      column += (size_t)rune_width;
      end += (size_t)(rune_length > 0 ? rune_length : 1);
    }
  if (end == start && end < input->length && input->text[end] != '\n')
    {
      /* A rune wider than a whole row never fits anywhere; emit it alone
         rather than looping forever on an empty row. */
      Rune rune;
      int rune_length = chartorune (&rune, (char *)input->text + end);

      end += (size_t)(rune_length > 0 ? rune_length : 1);
    }
  return end;
}

static void
draw_input (const EditorBuffer *input)
{
  size_t visible_height = (size_t)(BOTTOM_HEIGHT - 2);
  /* One blank column of slack keeps the cursor clear of the border when
     it sits at the end of a full row. */
  size_t wrap_width = (size_t)(terminal_width - 3);
  size_t cursor_row = 0;
  size_t cursor_column = 0;
  size_t cursor_visible_row = (size_t)-1;
  size_t first_visible_row = 0;
  size_t rows_drawn = 0;
  size_t pos = 0;
  size_t row = 0;
  int cursor_found = 0;

  /* Pass one: walk the soft-wrapped visual rows to find the row and
     column the cursor sits on, so the view can scroll to keep the cursor
     on screen however the text wraps. */
  for (;;)
    {
      size_t end = input_row_end (input, pos, wrap_width);

      if (!cursor_found && input->cursor >= pos && input->cursor <= end)
        {
          cursor_row = row;
          cursor_column = (size_t)editor_span_width (input->text + pos, input->cursor - pos);
          cursor_found = 1;
        }
      if (end >= input->length)
        break;
      pos = input->text[end] == '\n' ? end + 1 : end;
      row++;
    }
  if (cursor_row >= visible_height)
    first_visible_row = cursor_row - visible_height + 1;
  werase (input_window);
  box (input_window, 0, 0);
  redraw_input_title ();
  /* Pass two: draw the visible wrapped rows. A logical line that
     outgrows the text area continues on the next visual row the way a
     chat input box does, and once the cursor drops below the last
     visible row the view scrolls instead of pinning the cursor to the
     border; a wide rune never straddles two rows. */
  for (row = 0, pos = 0; rows_drawn < visible_height; row++)
    {
      size_t end = input_row_end (input, pos, wrap_width);

      if (row >= first_visible_row)
        {
          if (end > pos)
            mvwaddnstr (input_window, (int)rows_drawn + 1, 1, input->text + pos, (int)(end - pos));
          if (row == cursor_row)
            cursor_visible_row = rows_drawn;
          rows_drawn++;
        }
      if (end >= input->length)
        break;
      pos = input->text[end] == '\n' ? end + 1 : end;
    }
  /* Place the cursor after the row loop: mvwaddnstr resets the window
     cursor, so an in-loop wmove would only stick on the last row. */
  if (cursor_visible_row != (size_t)-1)
    wmove (input_window, (int)cursor_visible_row + 1, (int)cursor_column + 1);
  else
    wmove (input_window, 1, 1);
  wrefresh (input_window);
}

static int
write_all (int file_descriptor, const char *data, size_t length)
{
  while (length > 0)
    {
      ssize_t written = write (file_descriptor, data, length);

      if (written < 0 && errno == EINTR)
        continue;
      if (written <= 0)
        return -1;
      data += written;
      length -= (size_t)written;
    }
  return 0;
}

static void
submit_input (int agent_stdin, const char *line)
{
  size_t length = strlen (line);

  if (length == 0 && input_mode == INPUT_MULTILINE)
    return;
  if (write_all (agent_stdin, line, length) < 0
      || write_all (agent_stdin, input_mode == INPUT_MULTILINE ? "\n\n" : "\n", input_mode == INPUT_MULTILINE ? 2 : 1)
             < 0)
    {
      write_line (PANE_THOUGHTS, "error: unable to send prompt to agent");
      refresh_content_panes ();
      return;
    }
  if (length != 0)
    {
      if (prompt_cue_pending)
        /* The turn prompt's cue row is already the last thoughts line;
           the echo adds only the text beneath it. */
        prompt_cue_pending = 0;
      else
        write_line (PANE_THOUGHTS, "[You]:");
      write_multiline (PANE_THOUGHTS, line);
      /* The echo must reach the screen at once: a live-steering lull has
         the agent printing nothing, and the pad would otherwise hold the
         submitted direction invisible until its next output arrives. */
      refresh_content_panes ();
    }
}

static void
scroll_pane (PaneId pane_id, int amount)
{
  Pane *pane = &panes[pane_id];
  int start_y;
  int height;

  if (pane->border == NULL || pane->pad == NULL)
    return;

  pane->view_offset += amount;
  if (pane->view_offset < 0)
    pane->view_offset = 0;
  if (pane->view_offset > pane->line_count)
    pane->view_offset = pane->line_count;
  content_pane_geometry (pane_id, &start_y, &height);
  render_pane (pane_id, start_y, height);
  mvwprintw (panes[pane_id].border, 0, terminal_width - 12, " %5d ", pane->view_offset);
  wnoutrefresh (panes[pane_id].border);
  wrefresh (input_window);
}

/* Giving a pane the [*] focus marker also drops its scroll view, so the
   focused pane always shows the bottom of its output. */
static void
select_pane (PaneId pane_id)
{
  if (selected_pane == pane_id)
    return;
  selected_pane = pane_id;
  panes[pane_id].view_offset = 0;
}

static void
start_agent (const char *agent_path, int *agent_stdin, int *agent_stdout)
{
  int input_fds[2];
  int output_fds[2];
  pid_t child;

  if (pipe (input_fds) < 0)
    {
      endwin ();
      fprintf (stderr, "error: create agent input pipe: %s\n", strerror (errno));
      exit (1);
    }
  if (pipe (output_fds) < 0)
    {
      close (input_fds[0]);
      close (input_fds[1]);
      endwin ();
      fprintf (stderr, "error: create agent output pipe: %s\n", strerror (errno));
      exit (1);
    }
  child = fork ();
  if (child < 0)
    {
      close (input_fds[0]);
      close (input_fds[1]);
      close (output_fds[0]);
      close (output_fds[1]);
      endwin ();
      fprintf (stderr, "error: fork agent: %s\n", strerror (errno));
      exit (1);
    }
  if (child == 0)
    {
      int index;
      char *arguments[19 + 2 * MAX_ATTACHMENTS + 2 * MAX_LISP_LOADS + 2 * MAX_ADD_DIRECTORIES];
      int count = 0;

      dup2 (input_fds[0], STDIN_FILENO);
      dup2 (output_fds[1], STDOUT_FILENO);
      dup2 (output_fds[1], STDERR_FILENO);
      close (input_fds[0]);
      close (input_fds[1]);
      close (output_fds[0]);
      close (output_fds[1]);
      arguments[count++] = "ai";
      arguments[count++] = "--ui";
      if (workspace_directory != NULL)
        {
          arguments[count++] = "-C";
          arguments[count++] = (char *)workspace_directory;
        }
      for (index = 0; index < add_dir_count; index++)
        {
          arguments[count++] = "--add-dir";
          arguments[count++] = (char *)add_dir_paths[index];
        }
      if (full_access)
        arguments[count++] = "--full-access";
      if (quiet_flag)
        arguments[count++] = "--quiet";
      if (no_ask_flag)
        arguments[count++] = "--no-ask";
      if (no_agents_flag)
        arguments[count++] = "--no-agents";
      if (requested_session_name[0] != 0)
        {
          arguments[count++] = "-S";
          arguments[count++] = requested_session_name;
        }
      if (session_continue)
        arguments[count++] = "--continue";
      if (session_resume_path != NULL)
        {
          arguments[count++] = "--resume";
          arguments[count++] = (char *)session_resume_path;
        }
      for (index = 0; index < attachment_count; index++)
        {
          arguments[count++] = "-f";
          arguments[count++] = (char *)attachment_paths[index];
        }
      for (index = 0; index < load_count; index++)
        {
          arguments[count++] = "--load";
          arguments[count++] = (char *)load_paths[index];
        }
      if (model_override != NULL)
        {
          arguments[count++] = "-m";
          arguments[count++] = (char *)model_override;
        }
      if (timeout_override != NULL)
        {
          arguments[count++] = "-t";
          arguments[count++] = (char *)timeout_override;
        }
      if (think_override != NULL)
        {
          arguments[count++] = "--think";
          arguments[count++] = (char *)think_override;
        }
      arguments[count++] = NULL;
      execv (agent_path, arguments);
      _exit (127);
    }
  close (input_fds[0]);
  close (output_fds[1]);
  *agent_stdin = input_fds[1];
  *agent_stdout = output_fds[0];
  agent_pid = child;
}

/* Exit-cause record: a catchable fatal signal appends one line to
   ~/.ai/exit-causes.log before the default disposition kills this
   process, so the cause outlives the terminal that would otherwise
   take every on-screen clue with it. The log opens once at startup,
   long before a crash could arrive, and the handler stays
   async-signal-safe: one append write, no stdio, then the default
   disposition, so a waitpid reaper still sees the terminating
   signal. */
static int cause_fd = -1;

/* "frontend pid " or "backend pid ": fixed by the registration call,
   with its length, so the handler only stitches numbers onto it. */
static char cause_prefix[24];
static int cause_prefix_length;

/* The fixed text between the pid and the signal number. */
static const char cause_connector[] = " died on signal ";

/* Decimal without stdio: the handler may not call printf. */
static int
format_decimal (char *buffer, int value)
{
  char digits[10];
  int count = 0;
  int index;

  while (value > 0)
    {
      digits[count++] = (char) ('0' + value % 10);
      value /= 10;
    }
  if (count == 0)
    digits[count++] = '0';
  for (index = 0; index < count; index++)
    buffer[index] = digits[count - index - 1];
  return count;
}

/* Opens the append-only log, creating ~/.ai first when a fresh home
   lacks it; any failure leaves cause_fd at -1 and the rest of the run
   unchanged. */
static void
open_cause_log (const char *role)
{
  const char *home = getenv ("HOME");
  char path[4096];
  int length;

  if (home == NULL || home[0] == 0)
    return;
  if (snprintf (path, sizeof (path), "%s/.ai", home)
      >= (int) sizeof (path))
    return;
  mkdir (path, 0700);
  if (snprintf (path, sizeof (path), "%s/.ai/exit-causes.log", home)
      >= (int) sizeof (path))
    return;
  length = snprintf (cause_prefix, sizeof (cause_prefix), "%s pid ", role);
  if (length < 0 || length >= (int) sizeof (cause_prefix))
    return;
  cause_prefix_length = length;
  cause_fd = open (path, O_WRONLY | O_CREAT | O_APPEND, 0600);
  if (cause_fd < 0)
    cause_fd = -1;
}

static void
on_fatal_signal (int signal_number)
{
  char line[64];
  int length;

  if (cause_fd >= 0)
    {
      length = cause_prefix_length;
      memcpy (line, cause_prefix, (size_t) length);
      length += format_decimal (line + length, (int) getpid ());
      memcpy (line + length, cause_connector, sizeof (cause_connector) - 1);
      length += (int) sizeof (cause_connector) - 1;
      length += format_decimal (line + length, signal_number);
      line[length++] = '\n';
      if (write (cause_fd, line, (size_t) length) < 0)
        {
          /* Best effort: a lost line must not turn the fatal path
             into a second fault before the default disposition
             runs. */
        }
    }
  signal (signal_number, SIG_DFL);
  raise (signal_number);
}

static void
handle_agent_prompt (const char *line)
{
  int multiline;

  if (strcmp (line, "[You]: ") == 0 || strcmp (line, "[...]: ") == 0 || strcmp (line, "[steer]: ") == 0
      || strcmp (line, "[.....]: ") == 0)
    multiline = 1;
  else if (strcmp (line, "[a]llow, [e]dit, [s]teer without running, [n]o, [t]rust, [f]orce, [q]uit: ") == 0
           || strcmp (line, "[a]llow, [s]teer without applying, [n]o, [f]orce, [q]uit: ") == 0
           || strcmp (line, "[a]llow, [s]teer without stopping, [n]o, [f]orce, [q]uit: ") == 0
           || strcmp (line, "[edited command]: ") == 0
           || strcmp (line, "[s]teer before next AI request, Enter to continue, q quit: ") == 0
           || strcmp (line, "[answer]: ") == 0)
    multiline = 0;
  else
    return;
  set_input_mode (multiline ? INPUT_MULTILINE : INPUT_SINGLE_LINE);
}

/* Drain one chunk of agent output. Complete lines go through
   display_agent_line; the trailing partial line is painted into its pane as
   it grows, so streamed response text appears mid-line instead of waiting
   for the newline — except decision and question prompts, whose fragments
   never paint. */
static void
read_agent_output (int agent_stdout, int *agent_exited)
{
  static char pending[MAX_LINE];
  static size_t pending_length;
  char chunk[1024];
  struct pollfd descriptor = { agent_stdout, POLLIN, 0 };
  ssize_t received;

  /* Once a death is decoded the descriptor is closed and the argument
     parked at -1, so a lingering frontend rests on input alone instead
     of polling a dead pipe every tick. */
  if (agent_stdout < 0)
    return;
  if (poll (&descriptor, 1, 0) < 0 && errno != EINTR)
    return;
  if (descriptor.revents & (POLLHUP | POLLERR))
    *agent_exited = 1;
  if (!(descriptor.revents & POLLIN))
    return;
  received = read (agent_stdout, chunk, sizeof (chunk));
  if (received == 0)
    {
      *agent_exited = 1;
      return;
    }
  if (received < 0)
    {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
        return;
      *agent_exited = 1;
      return;
    }
  for (size_t index = 0; index < (size_t)received; index++)
    {
      if (pending_length == sizeof (pending) - 1 || chunk[index] == '\n' || chunk[index] == '\r')
        {
          pending[pending_length] = 0;
          /* The finished line replaces its live paint; marker routing and
             prompt handling still run exactly once, here. */
          erase_partial_line ();
          if (pending_length != 0)
            display_agent_line (pending);
          pending_length = 0;
        }
      else
        pending[pending_length++] = chunk[index];
    }
  if (pending_length > 0)
    {
      pending[pending_length] = 0;
      if (!partial_is_prompt (pending))
        paint_partial_line (pending);
    }
  refresh_content_panes ();
}

/* The panes keep their text only as pad rows, so the pager view means
   copying those rows into a temporary file and handing it to less on
   the real terminal. ncurses is suspended for the duration; less owns
   the tty through /dev/tty, and the caller's loop repaints everything
   once the pager exits. */
static void
dump_pane_to_pager (PaneId pane_id)
{
  Pane *pane = &panes[pane_id];
  char path[] = "/tmp/ai-tui-pane-XXXXXX";
  char executable_path[4096];
  chtype row_text[512];
  int width = terminal_width - 2;
  int fd;
  FILE *file;
  pid_t child;
  int status;

  if (width < 1)
    return;
  if (width > (int) (sizeof (row_text) / sizeof (row_text[0])))
    width = (int) (sizeof (row_text) / sizeof (row_text[0]));
  fd = mkstemp (path);
  if (fd < 0)
    return;
  file = fdopen (fd, "w");
  if (file == NULL)
    {
      close (fd);
      unlink (path);
      return;
    }
  for (int row = 0; row < pane->line_count; row++)
    {
      int length = mvwinchnstr (pane->pad, row, 0, row_text, width);
      int last = 0;

      if (length == ERR)
        continue;
      for (int column = 0; column < length; column++)
        {
          char character = (char) (row_text[column] & A_CHARTEXT);
          if (character != ' ' && character != 0)
            last = column + 1;
        }
      if (last == 0)
        continue;
      for (int column = 0; column < last; column++)
        fputc ((char) (row_text[column] & A_CHARTEXT), file);
      fputc ('\n', file);
    }
  fclose (file);

  endwin ();
  child = fork ();
  if (child == 0)
    {
      int tty = open ("/dev/tty", O_RDWR);
      if (tty >= 0)
        {
          dup2 (tty, 0);
          dup2 (tty, 1);
          dup2 (tty, 2);
          if (tty > 2)
            close (tty);
        }
      /* Prefer the built-in read-only pager in this same binary so
         F6 works even when `less` is not installed; resolve the
         sibling `ai` executable the same way the agent backend is
         launched, and fall back to `less` only if that fails. */
      const char *self = agent_executable_path (AGENT_EXEC_LINK,
                                                executable_path,
                                                sizeof (executable_path));
      if (self != NULL)
        {
          execl (self, "ai", "viewer", path, (char *) NULL);
          _exit (127);
        }
      execlp ("less", "less", path, (char *) NULL);
      _exit (127);
    }
  if (child > 0)
    {
      while (waitpid (child, &status, 0) < 0 && errno == EINTR)
        continue;
    }
  else
    {
      /* The fork failed; ncurses is already suspended, so restore the
         screen without paging. */
      clearok (curscr, TRUE);
      refresh ();
      redraw_layout ();
      draw_input (&input.editor);
      unlink (path);
      return;
    }
  unlink (path);
  clearok (curscr, TRUE);
  refresh ();
  redraw_layout ();
  draw_input (&input.editor);
}

static int
initialize_config (void)
{
  if (config_load () < 0)
    return -1;
  return 0;
}

int
tui_main (int argc, char **argv)
{
  char executable_path[4096];
  static const char agent_exec_link[] = AGENT_EXEC_LINK;
  static char input_text[MAX_INPUT_TEXT];
  struct sigaction action;
  const char *agent_path;
  int agent_stdin = -1;
  int agent_stdout = -1;
  int agent_exited = 0;
  int status;

  if (parse_arguments (argc, argv) < 0)
    return 2;
  if (initialize_config () < 0)
    return 2;
  /* --list and --prune are pre-flight verbs here too: they report on or
     clean up saved transcripts and exit before any screen or backend
     exists, with the workspace entered so the store resolves under -C
     like every other session operation. */
  if (session_verb != 0)
    {
      if (enter_workspace_for_verb () < 0)
        return 2;
      if (session_verb == 1)
        status = session_list ();
      else
        status = session_prune (prune_days);
      return status < 0 ? 1 : 0;
    }
  editor_init (&input.editor, input_text, sizeof (input_text));
  agent_path = agent_executable_path (agent_exec_link, executable_path,
                                      sizeof (executable_path));
  if (agent_path == NULL)
    {
      fprintf (stderr, "error: unable to locate the ai executable\n");
      return 1;
    }
  /* Writes into a dead backend's stdin — a submit or the ESC interrupt
     that lands after the pipe's far end closed — must not take the
     frontend down too: SIGPIPE is ignored and the failed write is read
     as backend-gone, never a crash. */
  signal (SIGPIPE, SIG_IGN);
  memset (&action, 0, sizeof (action));
  action.sa_handler = on_signal;
  sigemptyset (&action.sa_mask);
  sigaction (SIGINT, &action, NULL);
  sigaction (SIGTERM, &action, NULL);
  /* Catchable fatal signals append one cause line to the shared log
     before the default disposition kills the frontend; the log opens
     before initscr so the descriptor predates any crash. */
  open_cause_log ("frontend");
  action.sa_handler = on_fatal_signal;
  sigaction (SIGSEGV, &action, NULL);
  sigaction (SIGABRT, &action, NULL);
  sigaction (SIGBUS, &action, NULL);
  setlocale (LC_ALL, "");
  initscr ();
  /* keypad() makes ncurses hold a lone ESC while it waits to see whether
     arrow or function-key bytes follow; the default second of doubt
     would make the interrupt gesture feel dead. A tenth is far more
     than a terminal needs to deliver a whole sequence. */
  set_escdelay (100);
  initialize_styling ();
  nonl ();
  cbreak ();
  noecho ();
  raw ();
  getmaxyx (stdscr, terminal_height, terminal_width);
  if (terminal_height < MIN_TERMINAL_HEIGHT || terminal_width < MIN_TERMINAL_WIDTH)
    {
      endwin ();
      fprintf (stderr, "error: terminal must be at least %dx%d\n", MIN_TERMINAL_WIDTH, MIN_TERMINAL_HEIGHT);
      return 1;
    }
  redraw_layout ();
  start_agent (agent_path, &agent_stdin, &agent_stdout);
  wtimeout (input_window, 100);
  write_line (PANE_THOUGHTS, "F1 twice quits; F2/F3 max; Tab pane/max; F5 reset; F6 pager; PgUp/Dn scroll");
  refresh_content_panes ();
  draw_input (&input.editor);
  /* The pipe's close is decoded here, inside the loop, while the panes
     are still live. A death on a signal is the mystery worth lingering
     over: the notice is painted and the frontend keeps running — panes
     readable, quit gestures live — until the user quits, so the decode
     is not torn down a tick after it lands. A clean exit instead ends
     the session as it always has. Both kinds keep the decoded line for
     the reprint after endwin, because ending the screen erases the
     pane notice along with everything else on it. */
  static char backend_exit_line[96];
  static int backend_death_decoded;
  while (!interrupted)
    {
      static time_t status_second;
      int key = wgetch (input_window);

      read_agent_output (agent_stdout, &agent_exited);
      if (agent_exited && !backend_death_decoded)
        {
          int status;
          pid_t reaped = waitpid (agent_pid, &status, WNOHANG);

          if (reaped == agent_pid)
            {
              backend_death_decoded = 1;
              agent_pid = -1;
              /* The dead pipe has nothing left to deliver: close it so
                 a lingering frontend rests on input alone instead of
                 polling a corpse every tick. */
              if (agent_stdout >= 0)
                {
                  close (agent_stdout);
                  agent_stdout = -1;
                }
              /* No request can still be in flight against a dead
                 backend; settle the wait indicators so the linger
                 shows a finished screen, not a frozen working one. */
              ai_request_active = 0;
              live_steering_active = 0;
              jobs_longest_at_line = -1;
              if (WIFSIGNALED (status))
                {
                  snprintf (backend_exit_line, sizeof (backend_exit_line),
                            "[agent] backend ended on signal %d",
                            WTERMSIG (status));
                  write_line (PANE_COMMANDS, backend_exit_line);
                  refresh_content_panes ();
                  /* The linger: nothing here ends the session, so the
                     panes stay readable until the user quits. */
                }
              else
                {
                  /* Not a signal, and stops never surface without
                     WUNTRACED: this is a plain exit, and the frontend
                     follows the backend out as it always has. */
                  snprintf (backend_exit_line, sizeof (backend_exit_line),
                            "[agent] backend exited with code %d",
                            WEXITSTATUS (status));
                  write_line (PANE_COMMANDS, backend_exit_line);
                  refresh_content_panes ();
                  break;
                }
            }
          else if (reaped < 0)
            {
              /* No child left to decode: end the session rather than
                 linger on nothing. */
              backend_death_decoded = 1;
              agent_pid = -1;
              backend_exit_line[0] = 0;
              break;
            }
          /* reaped == 0: the pipe closed but the backend has not
             finished exiting yet; decode on a later tick. */
        }
      /* Two border numbers age without keys: the working wait while a
         request runs, and the job elapsed while a job runs; refresh the
         border that carries them — the commands one, or the thoughts one
         while F2 hides it — about once a second so they move without a
         key. */
      if ((ai_request_active || jobs_longest_at_line >= 0) && time (NULL) != status_second)
        {
          status_second = time (NULL);
          redraw_pane_border (status_border_pane ());
        }
      /* The quit hint outlives its two seconds: once the window closes
         with no second press, the input title returns to the key hints
         without waiting for the next key. */
      if (quit_press_time != 0 && time (NULL) - quit_press_time > 2)
        {
          quit_press_time = 0;
          redraw_input_title ();
        }
      if (key == ERR)
        continue;
      /* C-Q stays a one-press exit: a deliberate chord with no neighbor
         to mis-hit, and a way out even when the pair hint misbehaves. */
      if (key == 17)
        break;
      if (key == KEY_F (1) || key == 3)
        {
          /* raw() delivers Ctrl+C as a key, not a signal, and SIGINT
             would make the backend exit outright — so one press cannot
             cancel anything. F1 also sits beside F2/F3, so a mis-hit
             must cost a hint, not the session: the first press of
             either key announces the gesture in the input title, where
             the hands already are; a second press inside two seconds
             leaves. */
          if (quit_press_time != 0 && time (NULL) - quit_press_time <= 2)
            break;
          quit_press_time = time (NULL);
          redraw_input_title ();
          continue;
        }
      /* Any other key starts the pair over: typing between two presses
         is usage, not a quit. */
      if (quit_press_time != 0)
        {
          quit_press_time = 0;
          redraw_input_title ();
        }
      /* ESC is the interrupt gesture while the agent is busy: the byte
         travels to the backend's live-input poll, the request or command
         unwinds, and [request interrupted] comes back through the panes.
         At an idle prompt there is nothing to interrupt, and during a
         decision the backend blocks reading an answer line that must
         not swallow the byte — both leave ESC inert. */
      if (key == 27 && input_mode == INPUT_MULTILINE
          && (ai_request_active || live_steering_active))
        {
          if (write_all (agent_stdin, "\x1b", 1) < 0)
            {
              write_line (PANE_THOUGHTS, "error: unable to send the interrupt to agent");
              refresh_content_panes ();
            }
          continue;
        }
      if (key == KEY_RESIZE)
        {
          getmaxyx (stdscr, terminal_height, terminal_width);
          if (terminal_height < MIN_TERMINAL_HEIGHT || terminal_width < MIN_TERMINAL_WIDTH)
            break;
          redraw_layout ();
          draw_input (&input.editor);
          continue;
        }
      if (key == '\t')
        {
          /* While a pane is maximized, Tab swaps the maximization to the
             other pane directly; the equal split comes back through F5
             or the pane's own F-key, not through Tab. */
          if (pane_layout == PANE_LAYOUT_MAX_THOUGHTS
              || pane_layout == PANE_LAYOUT_MAX_COMMANDS)
            {
              int maximize_thoughts = pane_layout == PANE_LAYOUT_MAX_COMMANDS;

              select_pane (maximize_thoughts ? PANE_THOUGHTS : PANE_COMMANDS);
              pane_layout = maximize_thoughts ? PANE_LAYOUT_MAX_THOUGHTS
                                              : PANE_LAYOUT_MAX_COMMANDS;
            }
          else
            {
              select_pane (selected_pane == PANE_THOUGHTS
                             ? PANE_COMMANDS : PANE_THOUGHTS);
              pane_layout = PANE_LAYOUT_EQUAL;
            }
          redraw_layout ();
          draw_input (&input.editor);
          continue;
        }
      if (key == KEY_F (2))
        {
          select_pane (PANE_THOUGHTS);
          pane_layout = pane_layout == PANE_LAYOUT_MAX_THOUGHTS ? PANE_LAYOUT_EQUAL : PANE_LAYOUT_MAX_THOUGHTS;
          redraw_layout ();
          draw_input (&input.editor);
          continue;
        }
      if (key == KEY_F (3))
        {
          select_pane (PANE_COMMANDS);
          pane_layout = pane_layout == PANE_LAYOUT_MAX_COMMANDS ? PANE_LAYOUT_EQUAL : PANE_LAYOUT_MAX_COMMANDS;
          redraw_layout ();
          draw_input (&input.editor);
          continue;
        }
      if (key == KEY_F (5))
        {
          /* F5 is the single-key way back to the equal split from either
             maximized layout. */
          pane_layout = PANE_LAYOUT_EQUAL;
          redraw_layout ();
          draw_input (&input.editor);
          continue;
        }
      if (key == KEY_F (6))
        {
          /* One key for both panes: the pager follows the same [*]
             focus that Tab moves and PgUp/PgDn scroll. */
          dump_pane_to_pager (selected_pane);
          continue;
        }
      if (key == KEY_PPAGE)
        {
          scroll_pane (selected_pane, 3);
          continue;
        }
      if (key == KEY_NPAGE)
        {
          scroll_pane (selected_pane, -3);
          continue;
        }
      if (key == 1 || key == KEY_HOME)
        input.editor.cursor = editor_line_start (&input.editor, input.editor.cursor);
      else if (key == 5 || key == KEY_END)
        input.editor.cursor = editor_line_end (&input.editor, input.editor.cursor);
      else if (key == 2 || key == KEY_LEFT)
        editor_move_backward (&input.editor);
      else if (key == 6 || key == KEY_RIGHT)
        editor_move_forward (&input.editor);
      else if (key == 16 || key == KEY_UP)
        editor_move_line_up (&input.editor);
      else if (key == 14 || key == KEY_DOWN)
        editor_move_line_down (&input.editor);
      else if (key == KEY_BACKSPACE || key == 127 || key == 8)
        {
          if (input.pending_length != 0)
            input.pending_length = 0;
          else
            editor_delete_backward (&input.editor);
        }
      else if (key == 4)
        editor_delete_forward (&input.editor);
      else if (key == 21)
        {
          editor_clear (&input.editor);
          input.pending_length = 0;
        }
      else if (key == 11)
        editor_kill_line_end (&input.editor);
      else if (key == 23)
        {
          if (input.pending_length != 0)
            input.pending_length = 0;
          else
            editor_delete_word (&input.editor);
        }
      else if (key == 10 && input_mode == INPUT_MULTILINE)
        {
          if (editor_insert (&input.editor, "\n", 1) < 0)
            beep ();
        }
      else if (key == '\n' || key == KEY_ENTER || key == 13)
        {
          submit_input (agent_stdin, input.editor.text);
          editor_clear (&input.editor);
          input.pending_length = 0;
        }
      else if (key >= 32 && key != 127)
        {
          if (input.pending_length >= sizeof (input.pending))
            {
              beep ();
              input.pending_length = 0;
              draw_input (&input.editor);
              continue;
            }
          input.pending[input.pending_length++] = (unsigned char)key;
          if (fullrune ((char *)input.pending, (int)input.pending_length))
            {
              if (editor_insert (&input.editor, (const char *)input.pending, input.pending_length) < 0)
                beep ();
              input.pending_length = 0;
            }
        }
      draw_input (&input.editor);
    }
  /* The loop now ends three ways: the user quit a live session (the
     SIGTERM-and-drain path below, unchanged), the backend exited
     cleanly and the frontend follows it out, or the user quit the
     linger after a signaled death. Both death paths park the pid at -1
     once the corpse is reaped and close the pipe, so the block below,
     and the fd closes past it, only ever act on a backend that is
     still alive. */
  if (agent_pid > 0)
    {
      /* SIGTERM unwinds every backend state, but the closing writes,
         an in-flight tool body or the unwind's queued lines, still
         need the pipe drained to complete, and write_all retries EINTR
         unconditionally: a write blocked on a pipe nobody reads never
         returns. A plain waitpid stops reading at exactly that moment
         and wedges both processes. Drain while waiting and bound the
         wait: a backend that outlives the deadline is SIGKILLed. The
         transcript already holds every landed record, so nothing is
         lost that the hang would not lose too. */
      time_t deadline = time (NULL) + 5;

      kill (agent_pid, SIGTERM);
      for (;;)
        {
          pid_t reaped = waitpid (agent_pid, &status, WNOHANG);

          if (reaped == agent_pid)
            break;
          if (reaped < 0)
            break;
          if (time (NULL) >= deadline)
            {
              kill (agent_pid, SIGKILL);
              while (waitpid (agent_pid, &status, 0) < 0 && errno == EINTR)
                continue;
              break;
            }
          if (agent_stdout >= 0)
            {
              struct pollfd descriptor;
              char chunk[4096];
              ssize_t received;

              descriptor.fd = agent_stdout;
              descriptor.events = POLLIN;
              if (poll (&descriptor, 1, 100) > 0)
                {
                  received = read (agent_stdout, chunk, sizeof (chunk));
                  if (received <= 0)
                    usleep (100000);
                }
            }
          else
            usleep (100000);
        }
    }
  if (agent_stdin >= 0)
    close (agent_stdin);
  if (agent_stdout >= 0)
    close (agent_stdout);
  destroy_layout ();
  destroy_panes ();
  endwin ();
  /* Reprinted after endwin in both exit kinds: the teardown that
     follows a clean exit and the quit that ends a linger both erase
     the pane notice with the screen, so this plain line — above the
     returning shell prompt, and inside the pane's last frame where the
     terminal keeps one — is the record that outlives it. */
  if (backend_exit_line[0] != 0)
    {
      printf ("%s\n", backend_exit_line);
      fflush (stdout);
    }
  return 0;
}
