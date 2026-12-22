/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "version.h"

#include "cli.h"
#include "config.h"
#include "def.h"
#include "jobs.h"
#include "session.h"
#include "state.h"
#include "transport.h"
#include "util.h"

static const char *workspace_directory;
static const char *model_override;
static const char *think_override;
static const char *exec_prompt;
static const char *btw_question;
static int timeout_override = -1;
static int no_shell;
static int no_lisp_tools;
static int no_vcs;
static int no_ask;
static int quiet_output;
static int session_continue;
static const char *session_resume_path;
/* -l/--load Lisp startup files, in command-line order; the paths point
   into argv, which outlives parsing. */
static const char *load_files[MAX_LISP_LOADS];
static int load_file_count;

static CliAttachmentCollector attachment_collector;
static int attachments_queued;

void
cli_set_attachment_collector (CliAttachmentCollector collector)
{
  attachment_collector = collector;
}

static void
usage (FILE *stream)
{
  fprintf (stream, "Usage: ai [options]\n"
                   "       <command> | ai [options] -e <prompt>\n"
                   "\n"
                   "Options:\n"
                   "-C, --cwd <dir>      set the workspace directory\n"
                   "--add-dir <dir>      grant read-write access to a directory outside -C (up to 8)\n"
                   "--full-access        run commands without approval\n"
                   "--no-shell           file tools and task_state only; no terminal or job tools\n"
                   "--no-vcs             git commit, git tag, and git push fail; history stays with the operator\n"
                   "--no-lisp-tools      strip plugin-defined tools from the model's tool list\n"
                   "--no-ask             remove the ask_user tool; the model never asks questions\n"
                   "--quiet              fold AI command output on screen (same as /quiet)\n"
                   "-S, --session <name> save under ~/.ai/projects/<workspace>/<name>.jsonl\n"
                   "--continue           resume the newest saved session, or -S <name>'s\n"
                   "--resume <file>      resume a specific session file\n"
                   "--ui                 use the line-oriented UI protocol\n"
                   "-f <file>            attach a text file (up to 8 times)\n"
                   "-l, --load <file>    evaluate a Lisp file at startup (up to 8, in order)\n"
                   "-m, --model <name>   override AI_MODEL for this run\n"
                   "-t, --timeout <sec>  per-command timeout; 0 is unlimited\n"
                   "--think <level>      override AI_THINKING for this run (off, low, high, or max)\n"
                  "-e, -exec <prompt>   run one non-empty one-shot prompt\n"
                  "--btw <question>     ask the model one side question and exit\n"
                  "--init-config        write a ~/.ai/settings.json template and exit\n"
                   "--clean              remove stored job logs and exit\n"
                   "--list               list saved sessions, newest first, and exit\n"
                   "--prune <days>       remove saved sessions older than <days> (e.g. 30d) and exit\n"
                   "--help               show this help\n"
                   "--version            show version information\n"
                   "\n"
                   "Exit status:\n"
                   "0                    success\n"
                   "1                    runtime, API, or file error\n"
                   "2                    usage error\n"
                   "124                  API or command timeout\n"
                   "130                  cancelled by SIGINT\n"
                   "\n"
                   "Subcommands:\n"
                   "tui                  launch the terminal user interface\n"
                   "editor               launch the standalone multiline editor\n"
                   "\n"
                   "Environment configures AI_API_URL, AI_MODEL, AI_API_KEY or\n"
                   "OPENAI_API_KEY, AI_TIMEOUT_SECONDS and AI_COMMAND_TIMEOUT_SECONDS.\n"
                   "AI_TOOL_ROUNDS is also supported. Set AI_STREAM=0 to buffer responses\n"
                   "instead of streaming them, AI_LANDLOCK=0 to drop the OS-level workspace\n"
                   "sandbox, and NO_COLOR to disable styling.\n");
}

/* The session name becomes a filename in the store, so it must be a
   plain name: non-empty, within the buffer, and free of separators or
   the directory aliases. */
static int
valid_session_name (const char *name)
{
  size_t length = strlen (name);

  if (length == 0 || length >= MAX_NAME)
    return 0;
  if (strchr (name, '/') != NULL || strcmp (name, ".") == 0 || strcmp (name, "..") == 0)
    return 0;
  return 1;
}

/* -S names the transcript: once only, exclusive with --resume, and a
   plain filename part. */
static int
parse_session_flag (int argc, char **argv, int *index)
{
  if (++*index >= argc || argv[*index][0] == 0)
    {
      fprintf (stderr, "error: -S requires a session name\n");
      return -1;
    }
  if (session_named ())
    {
      fprintf (stderr, "error: -S may only be supplied once\n");
      return -1;
    }
  if (session_resume_path != NULL)
    {
      fprintf (stderr, "error: -S excludes --resume; the path already names a session\n");
      return -1;
    }
  if (!valid_session_name (argv[*index]))
    {
      fprintf (stderr, "error: -S session name must be a plain filename part of 1 to %d bytes\n", MAX_NAME);
      return -1;
    }
  session_set_name (argv[*index]);
  return 0;
}

/* --list and --prune are pre-flight verbs: they report on or clean up
   saved transcripts and exit before any conversation starts. The verb
   state is parse-time only; ai_main reads it through cli_session_verb
   after the workspace is entered, because .ai is scanned relative to
   the workspace root. */
static int session_verb; /* 0 none, 1 --list, 2 --prune */
static long session_prune_days;

/* A whole number of days, with or without the trailing d the usage
   text shows. One day is the floor — a horizon under a day would sweep
   every session — and a million days is the ceiling, which keeps
   days * 86400 inside time_t on every build. */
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

static int
parse_list_flag (void)
{
  if (session_verb != 0)
    {
      fprintf (stderr, "error: --list may only be supplied once and excludes --prune\n");
      return -1;
    }
  session_verb = 1;
  return 0;
}

static int
parse_prune_flag (int argc, char **argv, int *index)
{
  if (++*index >= argc || argv[*index][0] == 0)
    {
      fprintf (stderr, "error: --prune requires a number of days, e.g. --prune 30d\n");
      return -1;
    }
  if (session_verb != 0)
    {
      fprintf (stderr, "error: --prune may only be supplied once and excludes --list\n");
      return -1;
    }
  if (parse_prune_days (argv[*index], &session_prune_days) < 0)
    {
      fprintf (stderr, "error: --prune requires a number of days, e.g. --prune 30d\n");
      return -1;
    }
  session_verb = 2;
  return 0;
}

/* --resume points at an existing transcript file: once only, and
   exclusive with -S and --continue. */
static int
parse_resume_flag (int argc, char **argv, int *index)
{
  if (++*index >= argc || argv[*index][0] == 0)
    {
      fprintf (stderr, "error: --resume requires a session file\n");
      return -1;
    }
  if (session_resume_path != NULL || session_continue)
    {
      fprintf (stderr, "error: --resume may only be supplied once and excludes --continue\n");
      return -1;
    }
  if (session_named ())
    {
      fprintf (stderr, "error: --resume excludes -S; the path already names a session\n");
      return -1;
    }
  if (strlen (argv[*index]) >= MAX_PATH)
    {
      fprintf (stderr, "error: --resume path must be shorter than %zu bytes\n", (size_t)MAX_PATH);
      return -1;
    }
  session_resume_path = argv[*index];
  return 0;
}

/* -m overrides AI_MODEL for this run. */
static int
parse_model_flag (int argc, char **argv, int *index)
{
  if (++*index >= argc || argv[*index][0] == 0)
    {
      fprintf (stderr, "error: -m requires a model name\n");
      return -1;
    }
  if (strlen (argv[*index]) >= MAX_MODEL)
    {
      fprintf (stderr, "error: -m model name must be shorter than %zu bytes\n", (size_t)MAX_MODEL);
      return -1;
    }
  model_override = argv[*index];
  return 0;
}

/* -t bounds every command; 0 means unlimited. */
static int
parse_timeout_flag (int argc, char **argv, int *index)
{
  if (++*index >= argc || argv[*index][0] == 0)
    {
      fprintf (stderr, "error: -t requires a timeout in seconds\n");
      return -1;
    }
  if (timeout_override >= 0)
    {
      fprintf (stderr, "error: -t may only be supplied once\n");
      return -1;
    }
  timeout_override = transport_parse_timeout_seconds (argv[*index], MAX_TIMEOUT);
  if (timeout_override < 0)
    {
      fprintf (stderr, "error: -t must be 0 (unlimited) or at most %d seconds\n", MAX_TIMEOUT);
      return -1;
    }
  return 0;
}

/* Case-insensitive comparison against a lowercase word, so --think LOW
   and --think low select the same level. */
static int
matches_lowercase (const char *text, const char *word)
{
  size_t i;

  for (i = 0; text[i] != 0; i++)
    {
      int c = text[i];

      if (c >= 'A' && c <= 'Z')
        c += 'a' - 'A';
      if (c != word[i])
        return 0;
    }
  return word[i] == 0;
}

/* The canonical reasoning_effort for a --think level or an AI_THINKING
   value: off becomes none, the spelling the endpoint requires, while
   low, high, and max keep their names. NULL marks a rejected level, so
   the flag and the environment accept the same four spellings. */
const char *
cli_thinking_level (const char *level)
{
  if (matches_lowercase (level, "off"))
    return "none";
  if (matches_lowercase (level, "low"))
    return "low";
  if (matches_lowercase (level, "high"))
    return "high";
  if (matches_lowercase (level, "max"))
    return "max";
  return NULL;
}

/* --think overrides AI_THINKING for this run. */
static int
parse_think_flag (int argc, char **argv, int *index)
{
  const char *level;

  if (++*index >= argc || argv[*index][0] == 0)
    {
      fprintf (stderr, "error: --think requires a level\n");
      return -1;
    }
  if (think_override != NULL)
    {
      fprintf (stderr, "error: --think may only be supplied once\n");
      return -1;
    }
  level = cli_thinking_level (argv[*index]);
  if (level == NULL)
    {
      fprintf (stderr, "error: --think must be off, low, high, or max\n");
      return -1;
    }
  think_override = level;
  return 0;
}

/* -C scopes the run to one directory. */
static int
parse_cwd_flag (int argc, char **argv, int *index)
{
  if (++*index >= argc || argv[*index][0] == 0)
    {
      fprintf (stderr, "error: -C requires a directory\n");
      return -1;
    }
  if (workspace_directory != NULL)
    {
      fprintf (stderr, "error: -C may only be supplied once\n");
      return -1;
    }
  workspace_directory = argv[*index];
  return 0;
}

/* -f queues a file through the collector registered at startup; the
   queue only feeds -e and the interactive loop, so the flag also
   remembers that files were queued, for the --btw exclusion below. */
static int
parse_attachment_flag (int argc, char **argv, int *index)
{
  if (++*index >= argc || argv[*index][0] == 0)
    {
      fprintf (stderr, "error: -f requires a file path\n");
      return -1;
    }
  if (attachment_collector (argv[*index]) < 0)
    {
      fprintf (stderr, "error: at most %d files may be attached\n", MAX_ATTACHMENTS);
      return -1;
    }
  attachments_queued = 1;
  return 0;
}

/* -l queues a Lisp startup file; each loads at startup, in this order. */
static int
parse_load_flag (int argc, char **argv, int *index)
{
  if (++*index >= argc || argv[*index][0] == 0)
    {
      fprintf (stderr, "error: --load requires a Lisp file path\n");
      return -1;
    }
  if (load_file_count == MAX_LISP_LOADS)
    {
      fprintf (stderr, "error: at most %d files may be loaded\n", MAX_LISP_LOADS);
      return -1;
    }
  if (strlen (argv[*index]) >= MAX_PATH)
    {
      fprintf (stderr, "error: --load path must be shorter than %d bytes\n", MAX_PATH);
      return -1;
    }
  load_files[load_file_count++] = argv[*index];
  return 0;
}

/* The --add-dir extra-directory grants, in command-line order; each
   grants one directory read-write outside the -C workspace. The
   paths point into argv, which outlives parsing; roots_register
   realpaths them against the launch directory. */
static const char *add_dir_files[MAX_ADD_DIRECTORIES];
static int add_dir_file_count;

static int
parse_add_dir_flag (int argc, char **argv, int *index)
{
  if (++*index >= argc || argv[*index][0] == 0)
    {
      fprintf (stderr, "error: --add-dir requires a directory\n");
      return -1;
    }
  if (add_dir_file_count == MAX_ADD_DIRECTORIES)
    {
      fprintf (stderr, "error: at most %d extra directories may be granted\n", MAX_ADD_DIRECTORIES);
      return -1;
    }
  if (strlen (argv[*index]) >= MAX_PATH)
    {
      fprintf (stderr, "error: --add-dir path must be shorter than %d bytes\n", MAX_PATH);
      return -1;
    }
  add_dir_files[add_dir_file_count++] = argv[*index];
  return 0;
}

/* -e takes the one-shot prompt; a duplicate is a usage error. */
static int
parse_exec_flag (int argc, char **argv, int *index)
{
  if (exec_prompt != NULL)
    {
      usage (stderr);
      return -1;
    }
  if (++*index >= argc || argv[*index][0] == 0)
    {
      fprintf (stderr, "error: -exec requires a non-empty prompt\n");
      return -1;
    }
  if (strlen (argv[*index]) >= MAX_COMMAND)
    {
      fprintf (stderr, "error: -exec prompt must be shorter than %d bytes\n", MAX_COMMAND);
      return -1;
    }
  exec_prompt = argv[*index];
  return 0;
}

/* --btw takes the one-shot side question, the CLI analogue of /btw: a
   duplicate is a usage error. As with -e, the length bound is enforced
   where the request buffer is built, not here. */
static int
parse_btw_flag (int argc, char **argv, int *index)
{
  if (btw_question != NULL)
    {
      usage (stderr);
      return -1;
    }
  if (++*index >= argc || argv[*index][0] == 0)
    {
      fprintf (stderr, "error: --btw requires a non-empty question\n");
      return -1;
    }
  btw_question = argv[*index];
  return 0;
}

int
cli_parse_arguments (int argc, char **argv)
{
  int index;

  for (index = 1; index < argc; index++)
    {
      if (strcmp (argv[index], "--full-access") == 0)
        full_access = 1;
      else if (strcmp (argv[index], "--no-shell") == 0)
        no_shell = 1;
      else if (strcmp (argv[index], "--no-vcs") == 0)
        no_vcs = 1;
      else if (strcmp (argv[index], "--no-lisp-tools") == 0)
        no_lisp_tools = 1;
      else if (strcmp (argv[index], "--no-ask") == 0)
        no_ask = 1;
      else if (strcmp (argv[index], "--quiet") == 0)
        quiet_output = 1;
      else if (strcmp (argv[index], "-S") == 0 || strcmp (argv[index], "--session") == 0)
        {
          if (parse_session_flag (argc, argv, &index) < 0)
            return -1;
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
          if (parse_resume_flag (argc, argv, &index) < 0)
            return -1;
        }
      else if (strcmp (argv[index], "--ui") == 0)
        ui_mode = 1;
      else if (strcmp (argv[index], "-m") == 0 || strcmp (argv[index], "--model") == 0)
        {
          if (parse_model_flag (argc, argv, &index) < 0)
            return -1;
        }
      else if (strcmp (argv[index], "-t") == 0 || strcmp (argv[index], "--timeout") == 0)
        {
          if (parse_timeout_flag (argc, argv, &index) < 0)
            return -1;
        }
      else if (strcmp (argv[index], "--think") == 0)
        {
          if (parse_think_flag (argc, argv, &index) < 0)
            return -1;
        }
      else if (strcmp (argv[index], "-C") == 0 || strcmp (argv[index], "--cwd") == 0)
        {
          if (parse_cwd_flag (argc, argv, &index) < 0)
            return -1;
        }
      else if (strcmp (argv[index], "--add-dir") == 0)
        {
          if (parse_add_dir_flag (argc, argv, &index) < 0)
            return -1;
        }
      else if (strcmp (argv[index], "-f") == 0)
        {
          if (parse_attachment_flag (argc, argv, &index) < 0)
            return -1;
        }
      else if (strcmp (argv[index], "-l") == 0 || strcmp (argv[index], "--load") == 0)
        {
          if (parse_load_flag (argc, argv, &index) < 0)
            return -1;
        }
      else if (strcmp (argv[index], "-exec") == 0 || strcmp (argv[index], "-e") == 0)
        {
          if (parse_exec_flag (argc, argv, &index) < 0)
            return -1;
        }
      else if (strcmp (argv[index], "--btw") == 0)
        {
          if (parse_btw_flag (argc, argv, &index) < 0)
            return -1;
        }
      else if (strcmp (argv[index], "--help") == 0)
        {
          usage (stdout);
          exit (0);
        }
      else if (strcmp (argv[index], "--version") == 0)
        {
          print_formatted ("ai %s %s %s\n"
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
      else if (strcmp (argv[index], "--list") == 0)
        {
          if (parse_list_flag () < 0)
            return -1;
        }
      else if (strcmp (argv[index], "--prune") == 0)
        {
          if (parse_prune_flag (argc, argv, &index) < 0)
            return -1;
        }
      else
        {
          usage (stderr);
          return -1;
        }
    }
  /* The verbs stand alone whatever the argument order: a session
     named, continued, or resumed alongside --list or --prune would
     describe a run the verb never starts. */
  if (session_verb != 0
      && (session_named () || session_continue || session_resume_path != NULL))
    {
      fprintf (stderr, "error: %s stands alone; it excludes -S, --continue, and --resume\n",
               session_verb == 1 ? "--list" : "--prune");
      return -1;
    }
  /* --btw still stands alone as a conversation: a one-shot prompt or any
     named, continued, or resumed session would describe a conversation
     the side question never touches. Attachments and the TUI are out
     too: the side-question body carries only the question, so -f files
    would be dropped silently, and a --ui run would wait for a
     conversation loop this mode never enters. */
  if (btw_question != NULL
      && (exec_prompt != NULL || session_named () || session_continue
          || session_resume_path != NULL || attachments_queued || ui_mode))
    {
      fprintf (stderr, "error: --btw cannot be combined with -e, -S, --continue, --resume, -f, or --ui\n");
      return -1;
    }
  return 0;
}

const char *
cli_workspace_directory (void)
{
  return workspace_directory;
}

const char *
cli_model_override (void)
{
  return model_override;
}

const char *
cli_think_override (void)
{
  return think_override;
}

const char *
cli_exec_prompt (void)
{
  return exec_prompt;
}

const char *
cli_btw_question (void)
{
  return btw_question;
}

int
cli_timeout_override (void)
{
  return timeout_override;
}

int
cli_no_shell (void)
{
  return no_shell;
}

int
cli_no_lisp_tools (void)
{
  return no_lisp_tools;
}

int
cli_no_vcs (void)
{
  return no_vcs;
}

int
cli_no_ask (void)
{
  return no_ask;
}

int
cli_quiet (void)
{
  return quiet_output;
}

int
cli_session_continue (void)
{
  return session_continue;
}

const char *
cli_session_resume_path (void)
{
  return session_resume_path;
}

/* The requested pre-flight session verb: 0 for the usual conversational
   run, 1 after --list, 2 after --prune. */
int
cli_session_verb (void)
{
  return session_verb;
}

/* The parsed --prune horizon in days; meaningful only when the verb is
   prune. */
long
cli_session_prune_days (void)
{
  return session_prune_days;
}

int
cli_load_count (void)
{
  return load_file_count;
}

const char *
cli_load_path (int index)
{
  return index >= 0 && index < load_file_count ? load_files[index] : NULL;
}

/* The --add-dir grants in command-line order; NULL past the count.
   They ride only under -C, where roots_register reads them. */
int
cli_add_dir_count (void)
{
  return add_dir_file_count;
}

const char *
cli_add_dir_path (int index)
{
  return index >= 0 && index < add_dir_file_count ? add_dir_files[index] : NULL;
}
