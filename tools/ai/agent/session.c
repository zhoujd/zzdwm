/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "def.h"
#include "session.h"
#include "util.h"

/* -S <name>: the transcript persists to the store under
   ~/.ai/projects/<workspace-slug>/<name>.jsonl, bound by session_bind
   once the workspace is entered. Empty means the run is ephemeral — no
   transcript is written and the workspace itself is never touched. */
static char named_session[MAX_NAME];
static char session_path[MAX_PATH];
static int session_path_is_store;
static FILE *session_file;
static int session_save_failed;
static int replaying;
static int session_subagent;

/* --list and --prune need a bounded view of the store: the newest
   MAX_SESSION_SCAN transcripts, newest first. A larger directory keeps
   its newest files and drops the tail; equal mtimes keep first-seen
   order, the same tie rule find_newest_session always applied. */
#define MAX_SESSION_SCAN 64

typedef struct
{
  char name[MAX_NAME];
  char path[MAX_PATH];
  time_t modified;
  off_t size;
} SessionEntry;

static SessionEntry scanned_sessions[MAX_SESSION_SCAN];
static int scanned_session_count;

/* Sorted insert by mtime, newest first: an entry older than the whole
   kept set is dropped, and one newer than the oldest of a full set
   evicts that oldest to make room. The path arrives pre-built and
   length-checked by the caller, so it is copied verbatim rather than
   reassembled from the name: MAX_NAME alone would overrun MAX_PATH. */
static void
keep_session_entry (const char *name, size_t length, const char *path,
                    time_t modified, off_t size)
{
  SessionEntry *slot;
  int position = 0;
  int i;

  while (position < scanned_session_count
         && scanned_sessions[position].modified > modified)
    position++;
  if (position == MAX_SESSION_SCAN)
    return;
  if (scanned_session_count < MAX_SESSION_SCAN)
    scanned_session_count++;
  for (i = scanned_session_count - 1; i > position; i--)
    scanned_sessions[i] = scanned_sessions[i - 1];
  slot = &scanned_sessions[position];
  memcpy (slot->name, name, length);
  slot->name[length] = 0;
  snprintf (slot->path, sizeof (slot->path), "%s", path);
  slot->modified = modified;
  slot->size = size;
}

/* Scan the store directory for *.jsonl transcripts into
   scanned_sessions, reusing the discovery rules find_newest_session
   was written against: the suffix is the last .jsonl in the name, only
   regular files count, and directory order decides ties. Returns the
   entry count; a missing or unreadable store is zero entries, never an
   error, because an empty history is a normal state. */
static int
scan_sessions (const char *directory)
{
  DIR *handle;
  struct dirent *entry;

  scanned_session_count = 0;
  handle = opendir (directory);
  if (handle == NULL)
    return 0;
  while ((entry = readdir (handle)) != NULL)
    {
      char path[MAX_PATH];
      struct stat info;
      const char *suffix;
      size_t length;

      suffix = strrchr (entry->d_name, '.');
      if (suffix == NULL || strcmp (suffix, ".jsonl") != 0)
        continue;
      length = (size_t) (suffix - entry->d_name);
      if (length == 0 || length >= sizeof (scanned_sessions[0].name))
        continue;
      if (snprintf (path, sizeof (path), "%s/%s", directory, entry->d_name) >= (int) sizeof (path))
        continue;
      if (stat (path, &info) < 0 || !S_ISREG (info.st_mode))
        continue;
      keep_session_entry (entry->d_name, length, path, info.st_mtime, info.st_size);
    }
  closedir (handle);
  return scanned_session_count;
}

/* ~/.ai/projects/<slug>: the transcript store for the workspace the
   process entered. The slug is the absolute workspace path with every
   '/' (the leading one included) turned into '-', the convention
   ~/.claude/projects uses, so each workspace owns its sessions and the
   workspace itself is never written to. The slug is never decoded:
   two workspaces whose paths munge alike simply share a store. */
static int
store_directory (char *buffer, size_t capacity)
{
  const char *home = getenv ("HOME");
  char workspace[MAX_PATH];
  size_t i;
  int length;

  if (home == NULL || home[0] == 0)
    {
      fprintf (stderr, "error: HOME is not set; session transcripts live under ~/.ai/projects\n");
      return -1;
    }
  if (getcwd (workspace, sizeof (workspace)) == NULL)
    {
      fprintf (stderr, "error: cannot resolve the workspace for the session store: %s\n",
               strerror (errno));
      return -1;
    }
  for (i = 0; workspace[i] != 0; i++)
    if (workspace[i] == '/')
      workspace[i] = '-';
  length = snprintf (buffer, capacity, "%s/.ai/projects/%s", home, workspace);
  if (length < 0 || (size_t) length >= capacity)
    {
      fprintf (stderr, "error: the session store path under %s/.ai/projects does not fit\n", home);
      return -1;
    }
  return 0;
}

/* The store directory, computed once on first use from the workspace
   the process entered. NULL when it cannot be built; the reason is
   already on stderr, so callers turn the NULL into their own failure
   without printing a second message. */
const char *
session_store (void)
{
  static char store[MAX_PATH];

  if (store[0] != 0)
    return store;
  if (store_directory (store, sizeof (store)) < 0)
    return NULL;
  return store;
}

/* Give a named -S session its transcript target in the workspace's
   store. Called once from startup, after the workspace is entered and
   before anything could print or scan a session path — the parse-time
   -S recording cannot build the target itself, because flags parse in
   argv order and -S may precede -C. Returns -1 (message on stderr)
   when the store or the target path cannot be built, so the caller
   exits before the first request. */
int
session_bind (void)
{
  const char *store;
  int length;

  if (named_session[0] == 0)
    return 0;
  store = session_store ();
  if (store == NULL)
    return -1;
  length = snprintf (session_path, sizeof (session_path), "%s/%s.jsonl", store, named_session);
  if (length < 0 || (size_t) length >= sizeof (session_path))
    {
      fprintf (stderr, "error: the transcript path for session %s does not fit\n", named_session);
      return -1;
    }
  session_path_is_store = 1;
  return 0;
}

/* YYYY-MM-DD HH:MM in the local timezone, the shape the listing shows.
   Falls back to the raw seconds when the time cannot be broken down. */
static void
format_session_time (time_t when, char *text, size_t capacity)
{
  struct tm *broken;

  broken = localtime (&when);
  if (broken == NULL || strftime (text, capacity, "%Y-%m-%d %H:%M", broken) == 0)
    snprintf (text, capacity, "@%lld", (long long) when);
}

/* KiB-rounded sizes, the unit transcripts actually reach; plain bytes
   only for the tiny ones so the column stays honest. */
static void
format_session_size (off_t size, char *text, size_t capacity)
{
  if (size < 1024)
    snprintf (text, capacity, "%ld B", (long) size);
  else if (size < 1024 * 1024)
    snprintf (text, capacity, "%ld KiB", (long) ((size + 512) / 1024));
  else
    snprintf (text, capacity, "%ld MiB", (long) ((size + 512 * 1024) / (1024 * 1024)));
}

/* A buffered read tally, deliberately not a JSON parse: the listing
   reports how big the file is, not whether it is well formed. */
static long
count_session_lines (const char *path)
{
  FILE *file;
  char buffer[MAX_LINE];
  long lines = 0;
  int in_line = 0;

  file = fopen (path, "r");
  if (file == NULL)
    return 0;
  while (fgets (buffer, sizeof (buffer), file) != NULL)
    {
      size_t i;

      for (i = 0; buffer[i] != 0; i++)
        {
          if (buffer[i] == '\n')
            {
              lines++;
              in_line = 0;
            }
          else
            in_line = 1;
        }
    }
  if (in_line)
    lines++;
  fclose (file);
  return lines;
}

int
session_list (void)
{
  const char *directory = session_store ();
  int count;
  int i;

  if (directory == NULL)
    return -1;
  count = scan_sessions (directory);
  if (count == 0)
    {
      print_formatted ("[session] no sessions in %s\n", directory);
      return 0;
    }
  for (i = 0; i < count; i++)
    {
      SessionEntry *entry = &scanned_sessions[i];
      char stamp[24];
      char size_text[24];

      format_session_time (entry->modified, stamp, sizeof (stamp));
      format_session_size (entry->size, size_text, sizeof (size_text));
      print_formatted ("%-20s  %s  %9s  %6ld lines\n",
                       entry->name, stamp, size_text,
                       count_session_lines (entry->path));
    }
  return 0;
}

int
session_prune (long days)
{
  const char *directory = session_store ();
  time_t cutoff;
  char line[MAX_LINE];
  FILE *terminal = stdin;
  int from_tty = 0;
  int count;
  int doomed = 0;
  int status = 0;
  int i;
  size_t length;

  if (directory == NULL)
    return -1;
  count = scan_sessions (directory);
  cutoff = time (NULL) - (time_t) days * 86400;
  for (i = 0; i < count; i++)
    if (scanned_sessions[i].modified < cutoff)
      doomed++;
  if (doomed == 0)
    return 0;
  /* The answer must come from the human at the keyboard: stdin when it
     is the terminal, /dev/tty when a pipe carries the prompt instead,
     so piped input cannot confirm a deletion. */
  if (!isatty (STDIN_FILENO))
    {
      terminal = fopen ("/dev/tty", "r");
      if (terminal == NULL)
        {
          print_formatted ("error: prune confirmation needs /dev/tty when stdin is piped\n");
          return -1;
        }
      from_tty = 1;
    }
  if (isatty (STDOUT_FILENO))
    print_formatted ("prune %d session%s older than %ld day%s? [y/N] ",
                     doomed, doomed == 1 ? "" : "s", days, days == 1 ? "" : "s");
  else
    print_formatted ("prune %d session%s older than %ld day%s? [y/N]\n",
                     doomed, doomed == 1 ? "" : "s", days, days == 1 ? "" : "s");
  if (fgets (line, sizeof (line), terminal) == NULL)
    {
      if (from_tty)
        fclose (terminal);
      print_formatted ("[session] prune cancelled\n");
      return 0;
    }
  length = strlen (line);
  while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r'
                        || line[length - 1] == ' ' || line[length - 1] == '\t'))
    line[--length] = 0;
  if (length != 1 || (line[0] != 'y' && line[0] != 'Y'))
    {
      if (from_tty)
        fclose (terminal);
      print_formatted ("[session] prune cancelled\n");
      return 0;
    }
  for (i = 0; i < count; i++)
    {
      SessionEntry *entry = &scanned_sessions[i];

      if (entry->modified >= cutoff)
        continue;
      if (unlink (entry->path) < 0)
        {
          print_formatted ("error: cannot remove %s: %s\n",
                           entry->path, strerror (errno));
          status = -1;
        }
      else
        print_formatted ("[session] pruned %s\n", entry->path);
    }
  if (from_tty)
    fclose (terminal);
  return status;
}

void
session_set_name (const char *name)
{
  snprintf (named_session, sizeof (named_session), "%s", name);
  /* The target is bound after the workspace is entered: the store is
     keyed by the workspace path, which parse time does not know. */
  session_path[0] = 0;
  session_path_is_store = 0;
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
  /* An explicit --resume path is not a store target: its parent
     directory is the caller's responsibility. */
  session_path_is_store = 0;
}

void
session_target_clear (void)
{
  session_path[0] = 0;
  session_path_is_store = 0;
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

/* Create the store chain for a bound store target: ~/.ai,
   ~/.ai/projects, and the workspace's slug directory, each 0700 —
   transcripts are private per-user state. Levels that already exist
   keep their permissions; mkdir only adds what is missing. */
static void
ensure_store_directories (void)
{
  const char *store = session_store ();
  const char *home = getenv ("HOME");
  char path[MAX_PATH];

  if (store == NULL || home == NULL)
    return;
  if (snprintf (path, sizeof (path), "%s/.ai", home) < (int) sizeof (path))
    mkdir (path, 0700);
  if (snprintf (path, sizeof (path), "%s/.ai/projects", home) < (int) sizeof (path))
    mkdir (path, 0700);
  mkdir (store, 0700);
}

/* Session persistence: every non-system message is appended, one JSON
   object per line, so a restart can replay the conversation. The file is
   opened lazily on the first logged message and flushed per line, which
   keeps a kill from losing more than the in-flight line. Without -S,
   --continue, or --resume there is no session: nothing is written and
   no directory is created anywhere. */
static void
session_open (const char *mode)
{
  int needs_separator = 0;

  /* A subagent normally writes nothing: its transcript is the task tool
     result in the parent's session, and a second writer appending to
     the same file is corruption risk for no benefit — so a store
     target stays unwritten. The one exception is an explicit --resume
     path, which is how a delegated child is handed its own transcript
     file, one no other writer touches. */
  if (session_file != NULL || session_save_failed)
    return;
  if (session_path[0] == 0)
    return;
  if (session_subagent && session_path_is_store)
    return;
  if (session_path_is_store)
    ensure_store_directories ();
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

void
session_log_patch (const char *path, size_t hunks, const char *first)
{
  /* Same worst case as the read record: the path and the first line
     escape once for the record, and the record escapes again for the
     line. */
  static char line[4 * MAX_PATH + 2 * MAX_LEDGER_CMD + 320];
  char record[2 * MAX_PATH + MAX_LEDGER_CMD + 192];
  Buffer inner = { record, sizeof (record), 0 };
  Buffer buffer = { line, sizeof (line), 0 };

  if (replaying || session_save_failed)
    return;
  if (buffer_append_formatted (&inner, "{\"path\":") < 0 || append_json_text (&inner, path) < 0
      || buffer_append_formatted (&inner, ",\"hunks\":%zu", hunks) < 0)
    return;
  if (first != NULL && first[0] != 0
      && (buffer_append_string (&inner, ",\"first\":") < 0 || append_json_text (&inner, first) < 0))
    return;
  if (buffer_append_string (&inner, "}") < 0)
    return;
  if (buffer_append_formatted (&buffer, "{\"role\":\"_patch\",\"content\":") < 0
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
session_log_task (const char *text)
{
  char line[2 * MAX_SUMMARY + 32];
  Buffer buffer = { line, sizeof (line), 0 };

  if (buffer_append_string (&buffer, "{\"role\":\"_task\",\"content\":") < 0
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

int
find_newest_session (void)
{
  const char *directory = session_store ();

  /* scanned_sessions[0] is exactly the entry the inline scan selected:
   the greatest mtime, with first-seen order breaking ties, because a
   strictly newer entry never displaces an equal one and the newest
   file is always inside the bounded window. */
  if (directory == NULL)
    return -1;
  if (scan_sessions (directory) > 0)
    snprintf (session_path, sizeof (session_path), "%s",
              scanned_sessions[0].path);
  return 0;
}
