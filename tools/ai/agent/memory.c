/* SPDX-License-Identifier: GPL-3.0-or-later */
/* memory.c - durable per-workspace memory for the AI agent.

   Facts worth keeping across conversations live beside the session
   transcripts: one Markdown file per memory, plus a MEMORY.md index the
   next conversation can inject cheaply and then read only the files it
   needs. A missing store is not an error - loading yields nothing and
   the first save creates the directory, the same way a missing skills
   directory simply means no skills. */

#include "memory.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "cJSON.h"
#include "def.h"
#include "session.h"
#include "util.h"

static MemoryEntry entries[MEMORY_MAX_FILES];
static int entry_total;
static int entry_skipped;
static int entries_loaded;

static char listing[MEMORY_LISTING_SIZE + 1];
static char directory[MAX_PATH];
static int directory_state; /* 0 = unresolved, 1 = ready, -1 = unavailable */

/* The skill field copier: trim, strip one layer of quotes, and bound the
   copy to the destination. %.*s states the same bound as the size so
   -Wformat-truncation under -Werror can see the copy cannot run past the
   field; the output is identical either way. */
static void
copy_field (char *destination, size_t capacity, char *value)
{
  trim_spaces (value);
  strip_quotes (value);
  snprintf (destination, capacity, "%.*s", (int) (capacity - 1), value);
}

/* Kebab-case only: the name becomes a filename inside the store, so it
   may not carry a path separator, and it stays a readable slug in the
   index lines. */
static int
memory_name_valid (const char *name)
{
  size_t length = strlen (name);
  size_t index;

  if (length == 0 || length > MEMORY_MAX_NAME)
    return 0;
  if (name[0] == '-' || name[length - 1] == '-')
    return 0;
  for (index = 0; index < length; index++)
    {
      char letter = name[index];

      if ((letter < 'a' || letter > 'z') && (letter < '0' || letter > '9') && letter != '-')
        return 0;
      if (letter == '-' && name[index + 1] == '-')
        return 0;
    }
  return 1;
}

/* A description must stay on one line so the index keeps its one line
   per memory shape; a tab is the only control character allowed. */
static int
single_line (const char *text)
{
  const unsigned char *cursor = (const unsigned char *) text;

  for (; *cursor != 0; cursor++)
    if (*cursor != '\t' && *cursor < 0x20)
      return 0;
  return 1;
}

/* The memory directory is computed from the session store but never
   created here: reading a store that does not exist yet stays a silent
   no-op, and the first save makes the directory. */
const char *
memory_directory (void)
{
  const char *store;
  int length;

  if (directory_state != 0)
    return directory_state > 0 ? directory : NULL;
  directory_state = -1;
  store = session_store ();
  if (store == NULL)
    return NULL;
  length = snprintf (directory, sizeof (directory), "%s/memory", store);
  if (length < 0 || (size_t) length >= sizeof (directory))
    return NULL;
  directory_state = 1;
  return directory;
}

/* Parse the description from a memory file's frontmatter. The body after
   the closing --- is the content read_file returns verbatim. */
static int
read_memory_file (const char *path, MemoryEntry *entry)
{
  char line[1024];
  FILE *file;
  int frontmatter = 0;
  int description_seen = 0;

  file = fopen (path, "r");
  if (file == NULL)
    return -1;
  memset (entry, 0, sizeof (*entry));
  while (fgets (line, sizeof (line), file) != NULL)
    {
      size_t length = strlen (line);

      while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r'))
        length--;
      line[length] = 0;
      if (frontmatter == 0)
        {
          if (line[0] == 0)
            continue;
          if (strcmp (line, "---") != 0)
            break; /* no frontmatter: not a memory file */
          frontmatter = 1;
          continue;
        }
      if (strcmp (line, "---") == 0)
        break; /* the frontmatter ends; the body is the content */
      if (strncmp (line, "description:", 12) == 0 && description_seen == 0)
        {
          copy_field (entry->description, sizeof (entry->description), line + 12);
          description_seen = 1;
        }
    }
  fclose (file);
  return description_seen != 0 && entry->description[0] != 0 ? 0 : -1;
}

static int
find_entry (const char *name)
{
  int index;

  for (index = 0; index < entry_total; index++)
    if (strcmp (entries[index].name, name) == 0)
      return index;
  return -1;
}

/* Insertion sort keeps the index and the listing alphabetical, the same
   ordering skills use; saving an existing name refreshes in place. */
static void
insert_entry (const char *name, const char *description)
{
  int index;

  for (index = 0; index < entry_total; index++)
    if (strcmp (entries[index].name, name) == 0)
      {
        snprintf (entries[index].description, sizeof (entries[index].description), "%.*s",
                  (int) (sizeof (entries[index].description) - 1), description);
        return;
      }
  if (entry_total >= MEMORY_MAX_FILES)
    {
      entry_skipped++;
      return;
    }
  for (index = entry_total; index > 0 && strcmp (entries[index - 1].name, name) > 0; index--)
    entries[index] = entries[index - 1];
  snprintf (entries[index].name, sizeof (entries[index].name), "%.*s",
            (int) (sizeof (entries[index].name) - 1), name);
  snprintf (entries[index].description, sizeof (entries[index].description), "%.*s",
            (int) (sizeof (entries[index].description) - 1), description);
  entry_total++;
}

static void
remove_entry (const char *name)
{
  int index, shift;

  for (index = 0; index < entry_total; index++)
    if (strcmp (entries[index].name, name) == 0)
      {
        for (shift = index; shift + 1 < entry_total; shift++)
          entries[shift] = entries[shift + 1];
        entry_total--;
        return;
      }
}

void
memory_load (void)
{
  const char *base;
  DIR *handle;
  struct dirent *item;

  if (entries_loaded != 0)
    return;
  entries_loaded = 1;
  base = memory_directory ();
  if (base == NULL)
    return;
  handle = opendir (base);
  if (handle == NULL)
    return;
  while ((item = readdir (handle)) != NULL)
    {
      const char *dot = strrchr (item->d_name, '.');
      char name[MEMORY_MAX_NAME + 1];
      char path[MAX_PATH + MEMORY_MAX_NAME + 16];
      MemoryEntry entry;
      int length;

      if (dot == NULL || strcmp (dot, ".md") != 0)
        continue;
      if (strcmp (item->d_name, "MEMORY.md") == 0)
        continue; /* the index, not a memory */
      if ((size_t) (dot - item->d_name) == 0 || (size_t) (dot - item->d_name) > MEMORY_MAX_NAME)
        {
          entry_skipped++;
          continue;
        }
      memcpy (name, item->d_name, (size_t) (dot - item->d_name));
      name[dot - item->d_name] = 0;
      if (memory_name_valid (name) == 0)
        {
          entry_skipped++;
          continue;
        }
      length = snprintf (path, sizeof (path), "%s/%s.md", base, name);
      if (length < 0 || (size_t) length >= sizeof (path))
        {
          entry_skipped++;
          continue;
        }
      if (read_memory_file (path, &entry) < 0)
        {
          entry_skipped++;
          continue;
        }
      insert_entry (name, entry.description);
    }
  closedir (handle);
}

int
memory_count (void)
{
  memory_load ();
  return entry_total;
}

const MemoryEntry *
memory_at (int index)
{
  if (index < 0 || index >= entry_total)
    return NULL;
  return &entries[index];
}

const char *
memory_listing (void)
{
  size_t used = 0;
  int index;
  int omitted = 0;

  memory_load ();
  listing[0] = 0;
  for (index = 0; index < entry_total; index++)
    {
      char line[MEMORY_MAX_NAME + MEMORY_MAX_DESCRIPTION + 48];
      int length;

      length = snprintf (line, sizeof (line), "- [%s](%s.md) — %s\n", entries[index].name,
                         entries[index].name, entries[index].description);
      if (length < 0)
        continue;
      if ((size_t) length >= sizeof (line))
        length = (int) sizeof (line) - 1;
      if (used + (size_t) length > MEMORY_LISTING_SIZE)
        {
          omitted = entry_total - index;
          break;
        }
      memcpy (listing + used, line, (size_t) length);
      used += (size_t) length;
    }
  if (omitted > 0 || entry_skipped > 0)
    {
      char suffix[96];
      int length;

      if (omitted > 0)
        length = snprintf (suffix, sizeof (suffix), "... %d more memories not shown\n", omitted);
      else
        length = snprintf (suffix, sizeof (suffix), "... %d unreadable memory file%s skipped\n", entry_skipped,
                           entry_skipped == 1 ? "" : "s");
      if (length > 0 && (size_t) length < sizeof (suffix) && used + (size_t) length <= MEMORY_LISTING_SIZE)
        {
          memcpy (listing + used, suffix, (size_t) length);
          used += (size_t) length;
        }
    }
  listing[used] = 0;
  return listing;
}

/* Create every directory leading to the store, like mkdir -p: with no
   session ever recorded for this workspace, neither ~/.ai/projects nor
   the workspace's slug directory exists yet, and saving a memory must
   create them on demand. Levels that already exist keep their
   permissions; mkdir only adds what is missing, each 0700 — memories
   are private per-user state. The note carries the error when a level
   cannot be created. */
static int
memory_store_create (const char *base, char *note, size_t note_capacity)
{
  char partial[MAX_PATH];
  const char *slash;

  for (slash = base + 1; (slash = strchr (slash, '/')) != NULL; slash++)
    {
      size_t length = (size_t) (slash - base);

      if (length >= sizeof (partial))
        break;
      memcpy (partial, base, length);
      partial[length] = 0;
      if (mkdir (partial, 0700) != 0 && errno != EEXIST)
        {
          snprintf (note, note_capacity, "Error: cannot create the memory store %s: %s", partial, strerror (errno));
          return -1;
        }
    }
  if (mkdir (base, 0700) != 0 && errno != EEXIST)
    {
      snprintf (note, note_capacity, "Error: cannot create the memory store %s: %s", base, strerror (errno));
      return -1;
    }
  return 0;
}

/* Resolve and create the store for a write; the note carries the error
   when the directory cannot exist. */
static const char *
memory_store_ready (char *note, size_t note_capacity)
{
  const char *base = memory_directory ();

  if (base == NULL)
    {
      snprintf (note, note_capacity, "Error: the memory store is unavailable for this workspace.");
      return NULL;
    }
  if (memory_store_create (base, note, note_capacity) < 0)
    return NULL;
  return base;
}

/* Rewrite the whole index through a temporary file and a rename, so a
   crash mid-rewrite leaves the previous index intact. Every successful
   save rebuilds it from the in-memory table, so a failed rewrite heals
   on the next one. */
static int
rewrite_index (const char *base, char *note, size_t note_capacity)
{
  char path[MAX_PATH + 16];
  char temp[MAX_PATH + 24];
  FILE *file;
  int index;
  int failed = 0;
  int length;

  length = snprintf (path, sizeof (path), "%s/MEMORY.md", base);
  if (length < 0 || (size_t) length >= sizeof (path))
    {
      snprintf (note, note_capacity, "Error: the memory index path does not fit.");
      return -1;
    }
  length = snprintf (temp, sizeof (temp), "%s/.MEMORY.md.tmp", base);
  if (length < 0 || (size_t) length >= sizeof (temp))
    {
      snprintf (note, note_capacity, "Error: the memory index path does not fit.");
      return -1;
    }
  file = fopen (temp, "w");
  if (file == NULL)
    {
      snprintf (note, note_capacity, "Error: cannot write the memory index %s: %s", path, strerror (errno));
      return -1;
    }
  fprintf (file, "<!-- regenerated by the memory tool; edit the linked files instead -->\n");
  for (index = 0; index < entry_total; index++)
    fprintf (file, "- [%s](%s.md) — %s\n", entries[index].name, entries[index].name, entries[index].description);
  if (fflush (file) != 0 || ferror (file) != 0)
    failed = 1;
  if (fclose (file) != 0)
    failed = 1;
  if (failed != 0 || rename (temp, path) != 0)
    {
      remove (temp);
      snprintf (note, note_capacity, "Error: cannot rewrite the memory index %s: %s", path, strerror (errno));
      return -1;
    }
  return 0;
}

static int
memory_save (const char *name, const char *description, const char *content, char *note, size_t note_capacity)
{
  const char *base;
  char path[MAX_PATH + MEMORY_MAX_NAME + 16];
  char temp[MAX_PATH + MEMORY_MAX_NAME + 24];
  FILE *file;
  size_t content_length;
  int length;

  if (entry_total >= MEMORY_MAX_FILES && find_entry (name) < 0)
    {
      snprintf (note, note_capacity, "Error: the memory store already holds %d memories; delete one first.",
                MEMORY_MAX_FILES);
      return 0;
    }
  base = memory_store_ready (note, note_capacity);
  if (base == NULL)
    return 0;
  length = snprintf (path, sizeof (path), "%s/%s.md", base, name);
  if (length < 0 || (size_t) length >= sizeof (path))
    {
      snprintf (note, note_capacity, "Error: the memory file path for %s does not fit.", name);
      return 0;
    }
  length = snprintf (temp, sizeof (temp), "%s.tmp", path);
  if (length < 0 || (size_t) length >= sizeof (temp))
    {
      snprintf (note, note_capacity, "Error: the memory file path for %s does not fit.", name);
      return 0;
    }
  /* Write beside the target and rename over it, so a failed save leaves
     an existing memory untouched rather than truncated. */
  file = fopen (temp, "w");
  if (file == NULL)
    {
      snprintf (note, note_capacity, "Error: cannot write %s: %s", path, strerror (errno));
      return 0;
    }
  fprintf (file, "---\ndescription: %s\n---\n\n", description);
  content_length = strlen (content);
  fwrite (content, 1, content_length, file);
  if (content[content_length - 1] != '\n')
    fputc ('\n', file);
  if (fflush (file) != 0 || ferror (file) != 0 || fclose (file) != 0 || rename (temp, path) != 0)
    {
      remove (temp);
      snprintf (note, note_capacity, "Error: cannot write %s: %s", path, strerror (errno));
      return 0;
    }
  insert_entry (name, description);
  if (rewrite_index (base, note, note_capacity) < 0)
    return 0; /* the memory file is saved; the note reports the index failure */
  snprintf (note, note_capacity, "saved %s", name);
  return 0;
}

static int
memory_delete (const char *name, char *note, size_t note_capacity)
{
  const char *base;
  char path[MAX_PATH + MEMORY_MAX_NAME + 16];
  int length;

  base = memory_directory ();
  if (base == NULL)
    {
      snprintf (note, note_capacity, "Error: the memory store is unavailable for this workspace.");
      return 0;
    }
  length = snprintf (path, sizeof (path), "%s/%s.md", base, name);
  if (length < 0 || (size_t) length >= sizeof (path))
    {
      snprintf (note, note_capacity, "Error: the memory file path for %s does not fit.", name);
      return 0;
    }
  if (remove (path) != 0)
    {
      snprintf (note, note_capacity, "Error: cannot delete %s: %s", path, strerror (errno));
      return 0;
    }
  remove_entry (name);
  if (rewrite_index (base, note, note_capacity) < 0)
    return 0;
  snprintf (note, note_capacity, "deleted %s", name);
  return 0;
}

static const char *
memory_string (cJSON *object, const char *key)
{
  cJSON *item = cJSON_GetObjectItem (object, key);

  if (item == NULL || cJSON_IsString (item) == 0)
    return NULL;
  return item->valuestring;
}

int
memory_apply (const char *arguments, char *note, size_t note_capacity)
{
  cJSON *root;
  const char *action;
  const char *name;

  note[0] = 0;
  root = cJSON_Parse (arguments != NULL ? arguments : "");
  if (root == NULL)
    {
      snprintf (note, note_capacity, "Error: memory arguments are not valid JSON.");
      return 0;
    }
  if (cJSON_IsObject (root) == 0)
    {
      snprintf (note, note_capacity, "Error: memory arguments are not a JSON object.");
      cJSON_Delete (root);
      return 0;
    }
  action = memory_string (root, "action");
  name = memory_string (root, "name");
  if (action == NULL || name == NULL)
    {
      snprintf (note, note_capacity, "Error: memory needs a string action (save or delete) and a string name.");
      cJSON_Delete (root);
      return 0;
    }
  /* The name reaches the filesystem, so it is validated before either
     action touches a path. */
  if (memory_name_valid (name) == 0)
    {
      snprintf (note, note_capacity,
                "Error: memory names are at most %d lowercase letters, digits, and single hyphens.", MEMORY_MAX_NAME);
      cJSON_Delete (root);
      return 0;
    }
  if (strcmp (action, "save") == 0)
    {
      const char *description = memory_string (root, "description");
      const char *content = memory_string (root, "content");

      if (description == NULL || content == NULL)
        snprintf (note, note_capacity, "Error: saving a memory needs a string description and string content.");
      else if (description[0] == 0)
        snprintf (note, note_capacity, "Error: the memory description is empty.");
      else if (strlen (description) > MEMORY_MAX_DESCRIPTION)
        snprintf (note, note_capacity, "Error: the memory description exceeds %d characters.", MEMORY_MAX_DESCRIPTION);
      else if (single_line (description) == 0)
        snprintf (note, note_capacity, "Error: the memory description must be a single line.");
      else if (content[0] == 0)
        snprintf (note, note_capacity, "Error: the memory content is empty.");
      else if (strlen (content) > MEMORY_MAX_CONTENT)
        snprintf (note, note_capacity, "Error: the memory content exceeds %d characters.", MEMORY_MAX_CONTENT);
      else
        memory_save (name, description, content, note, note_capacity);
    }
  else if (strcmp (action, "delete") == 0)
    memory_delete (name, note, note_capacity);
  else
    snprintf (note, note_capacity, "Error: unknown memory action %s; use save or delete.", action);
  cJSON_Delete (root);
  return 0;
}
