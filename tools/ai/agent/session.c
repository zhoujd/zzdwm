#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "def.h"
#include "session.h"
#include "util.h"

/* -S <name>: the transcript persists to .ai/<name>.jsonl. Empty means the
   run is ephemeral — no transcript and no .ai/ directory created. */
static char named_session[MAX_NAME];
static char session_path[MAX_PATH];
static FILE *session_file;
static int session_save_failed;
static int replaying;
static int session_subagent;

void
session_set_name (const char *name)
{
  snprintf (named_session, sizeof (named_session), "%s", name);
  snprintf (session_path, sizeof (session_path), ".ai/%s.jsonl", named_session);
}

int
session_named (void)
{
  return named_session[0] != 0;
}

const char *
session_name (void)
{
  return named_session;
}

void
session_target_set (const char *path)
{
  snprintf (session_path, sizeof (session_path), "%s", path);
}

void
session_target_clear (void)
{
  session_path[0] = 0;
}

const char *
session_target (void)
{
  return session_path;
}

void
session_subagent_set (int active)
{
  session_subagent = active;
}

int
session_replaying (void)
{
  return replaying;
}

void
session_replay_begin (void)
{
  replaying = 1;
}

void
session_replay_end (void)
{
  replaying = 0;
}

/* Session persistence: every non-system message is appended, one JSON
   object per line, so a restart can replay the conversation. The file is
   opened lazily on the first logged message and flushed per line, which
   keeps a kill from losing more than the in-flight line. Without -S,
   --continue, or --resume there is no session: nothing is written and
   .ai/ is never created. */
static void
session_open (const char *mode)
{
  int needs_separator = 0;

  /* A subagent's transcript is the task tool result in the parent's
     session; a second writer appending to the same file is corruption
     risk for no benefit. */
  if (session_file != NULL || session_save_failed || session_subagent)
    return;
  if (session_path[0] == 0)
    return;
  /* Only the built-in .ai/<name>.jsonl location needs the directory;
     an explicit --resume path is responsible for its own parent. */
  if (strncmp (session_path, ".ai/", 4) == 0)
    mkdir (".ai", 0777);
  if (mode[0] == 'a')
    {
      /* A kill can leave a half-written final line; appending straight
         after it would glue two records together. */
      FILE *probe = fopen (session_path, "rb");

      if (probe != NULL)
        {
          if (fseek (probe, -1, SEEK_END) == 0 && fgetc (probe) != '\n')
            needs_separator = 1;
          fclose (probe);
        }
    }
  session_file = fopen (session_path, mode);
  if (session_file == NULL)
    {
      session_save_failed = 1;
      print_formatted ("[session] cannot open %s for saving: %s\n", session_path, strerror (errno));
      return;
    }
  if (needs_separator)
    fputc ('\n', session_file);
}

/* /new starts a fresh conversation, so the transcript restarts too;
   --continue then replays what was on screen, not replaced context. */
void
session_restart (void)
{
  if (session_file != NULL)
    fclose (session_file);
  session_file = NULL;
  session_save_failed = 0;
  session_open ("w");
}

void
session_write_line (const char *line, size_t length)
{
  session_open ("a");
  if (session_file == NULL)
    return;
  if (fwrite (line, 1, length, session_file) != length || fputc ('\n', session_file) == EOF
      || fflush (session_file) != 0 || fdatasync (fileno (session_file)) < 0)
    {
      print_formatted ("[session] write failed; saving disabled: %s\n", strerror (errno));
      fclose (session_file);
      session_file = NULL;
      session_save_failed = 1;
    }
}

void
session_log_plan (const char *checklist)
{
  char line[2 * MAX_PLAN + 32];
  Buffer buffer = { line, sizeof (line), 0 };

  if (replaying || session_save_failed)
    return;
  if (buffer_append_string (&buffer, "{\"role\":\"_plan\",\"content\":") < 0
      || append_json_text (&buffer, checklist) < 0 || buffer_append_string (&buffer, "}") < 0)
    return;
  session_write_line (line, buffer.length);
}

void
session_log_tasks (const char *state_json)
{
  /* The escaped record can reach twice the canonical state size, which
     is far past a sane stack frame, so the line is a static. */
  static char line[2 * MAX_TASK_JSON + 40];
  Buffer buffer = { line, sizeof (line), 0 };

  if (replaying || session_save_failed)
    return;
  if (buffer_append_string (&buffer, "{\"role\":\"_tasks\",\"content\":") < 0
      || append_json_text (&buffer, state_json) < 0 || buffer_append_string (&buffer, "}") < 0)
    return;
  session_write_line (line, buffer.length);
}

void
session_log_read (const char *path, long offset, long limit, int is_dir, const char *command)
{
  /* The path escapes once for the record and the record escapes again
     for the line, so the worst case needs four path lengths; the
     command field arrives already ledger-truncated. */
  static char line[4 * MAX_PATH + 320];
  char record[2 * MAX_PATH + 192];
  Buffer inner = { record, sizeof (record), 0 };
  Buffer buffer = { line, sizeof (line), 0 };

  if (replaying || session_save_failed)
    return;
  if (buffer_append_formatted (&inner, "{\"path\":") < 0 || append_json_text (&inner, path) < 0
      || buffer_append_formatted (&inner, ",\"offset\":%ld,\"limit\":%ld,\"dir\":%d", offset, limit,
                                  is_dir ? 1 : 0)
         < 0)
    return;
  if (command != NULL && command[0] != 0
      && (buffer_append_string (&inner, ",\"cmd\":") < 0 || append_json_text (&inner, command) < 0))
    return;
  if (buffer_append_string (&inner, "}") < 0)
    return;
  if (buffer_append_formatted (&buffer, "{\"role\":\"_read\",\"content\":") < 0
      || append_json_text (&buffer, record) < 0 || buffer_append_string (&buffer, "}") < 0)
    return;
  session_write_line (line, buffer.length);
}

int
session_log_summary (const char *text)
{
  char line[2 * MAX_SUMMARY + 32];
  Buffer buffer = { line, sizeof (line), 0 };

  if (buffer_append_string (&buffer, "{\"role\":\"_summary\",\"content\":") < 0
      || append_json_text (&buffer, text) < 0 || buffer_append_string (&buffer, "}") < 0)
    return -1;
  session_write_line (line, buffer.length);
  return 0;
}

int
session_rewrite_begin (void)
{
  if (session_save_failed || session_subagent)
    return 0;
  if (session_file != NULL)
    fclose (session_file);
  session_file = NULL;
  session_open ("w");
  return session_file != NULL;
}

void
find_newest_session (void)
{
  DIR *directory = opendir (".ai");
  struct dirent *entry;
  time_t newest = -1;

  if (directory == NULL)
    return;
  while ((entry = readdir (directory)) != NULL)
    {
      const char *suffix = strrchr (entry->d_name, '.');
      char path[MAX_PATH];
      struct stat info;

      if (suffix == NULL || strcmp (suffix, ".jsonl") != 0)
        continue;
      if (snprintf (path, sizeof (path), ".ai/%s", entry->d_name) >= (int)sizeof (path))
        continue;
      if (stat (path, &info) < 0 || !S_ISREG (info.st_mode))
        continue;
      if (info.st_mtime > newest)
        {
          newest = info.st_mtime;
          snprintf (session_path, sizeof (session_path), "%s", path);
        }
    }
  closedir (directory);
}
