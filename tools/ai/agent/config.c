/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ~/.ai/settings.json: user-level settings. The ten environment-name
   keys keep their names and string semantics inside an "env" object,
   so the four-layer precedence carries over unchanged, and the
   permissions object holds the additionalDirectories grants. An
   unknown key — at the top level or inside env — an unknown
   permissions member, or malformed JSON is a hard error because a
   silently ignored typo is a setting that quietly never applies. A
   known environment key sitting at the top level is refused with a
   hint to move it under env, so the flat layout an older scaffold
   wrote surfaces on the next run instead of lingering. AI_SUBAGENT is
   an internal parent-to-child marker and OPENAI_API_KEY an
   environment fallback, so neither is accepted here. The legacy
   ~/.ai/config is still read when the new file is absent, so nothing
   breaks on upgrade. */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "cJSON.h"
#include "config.h"
#include "def.h"

#define MAX_CONFIG_KEYS 16
#define MAX_CONFIG_VALUE 512
#define MAX_CONFIG_DIRECTORIES MAX_ADD_DIRECTORIES
/* Every key and directory fits many times over; a larger file is a
   mistake, not a configuration. */
#define MAX_SETTINGS_FILE (32 * 1024)

static const char *const config_keys[] = {
  "AI_API_URL",                  "AI_MODEL",
  "AI_API_KEY",                  "AI_TIMEOUT_SECONDS",
  "AI_COMMAND_TIMEOUT_SECONDS",  "AI_TOOL_ROUNDS",
  "AI_WRAPUP_ROUNDS",            "AI_THINKING",
  "AI_STREAM",                   "AI_LANDLOCK",
};

static struct
{
  char key[32];
  char value[MAX_CONFIG_VALUE];
} config_entries[MAX_CONFIG_KEYS];
static int config_count;

/* The permissions.additionalDirectories grants, tilde-expanded at
   parse; roots_register realpaths them against the launch directory. */
static char config_directories[MAX_CONFIG_DIRECTORIES][MAX_CONFIG_VALUE];
static int config_directory_count;

/* Every key with its live default: --init-config scaffolds a file
   whose values all equal the built-in defaults, so parsing the fresh
   template changes no behavior. The empty-string values are the
   neutral form of their unset keys — an empty AI_API_KEY sends no
   Authorization header and an empty AI_THINKING leaves the depth to
   the model. */
static const char config_template[] =
    "{\n"
    "  \"env\": {\n"
    "    \"AI_API_URL\": \"" DEFAULT_ENDPOINT "\",\n"
    "    \"AI_MODEL\": \"glm-5.3\",\n"
    "    \"AI_API_KEY\": \"\",\n"
    "    \"AI_TIMEOUT_SECONDS\": \"300\",\n"
    "    \"AI_COMMAND_TIMEOUT_SECONDS\": \"600\",\n"
    "    \"AI_TOOL_ROUNDS\": \"128\",\n"
    "    \"AI_WRAPUP_ROUNDS\": \"16\",\n"
    "    \"AI_THINKING\": \"\",\n"
    "    \"AI_STREAM\": \"1\",\n"
    "    \"AI_LANDLOCK\": \"1\"\n"
    "  },\n"
    "  \"permissions\": {\n"
    "    \"additionalDirectories\": []\n"
    "  }\n"
    "}\n";

static void
trim_spaces (char *text)
{
  size_t length = strlen (text);
  size_t start = 0;

  while (start < length && (text[start] == ' ' || text[start] == '\t'))
    start++;
  while (
      length > start
      && (text[length - 1] == ' ' || text[length - 1] == '\t' || text[length - 1] == '\r' || text[length - 1] == '\n'))
    length--;
  memmove (text, text + start, length - start);
  text[length - start] = 0;
}

static void
strip_quotes (char *text)
{
  size_t length = strlen (text);

  if (length < 2)
    return;
  if ((text[0] == '"' && text[length - 1] == '"') || (text[0] == '\'' && text[length - 1] == '\''))
    {
      memmove (text, text + 1, length - 2);
      text[length - 2] = 0;
    }
}

const char *
config_value (const char *key)
{
  const char *value = getenv (key);
  int index;

  if (value != NULL)
    return value;
  for (index = 0; index < config_count; index++)
    if (strcmp (config_entries[index].key, key) == 0)
      return config_entries[index].value;
  return NULL;
}

int
config_additional_directory_count (void)
{
  return config_directory_count;
}

const char *
config_additional_directory (int index)
{
  return index >= 0 && index < config_directory_count ? config_directories[index] : NULL;
}

static int
config_known (const char *key)
{
  size_t index;

  for (index = 0; index < sizeof (config_keys) / sizeof (config_keys[0]); index++)
    if (strcmp (config_keys[index], key) == 0)
      return 1;
  return 0;
}

/* Bounds are checked here as well as at the call sites so the plain
   strcpy copies below cannot overflow. */
static int
config_store (const char *key, const char *value)
{
  int index;

  if (strlen (key) >= sizeof (config_entries[0].key) || strlen (value) >= sizeof (config_entries[0].value))
    return -1;
  for (index = 0; index < config_count; index++)
    if (strcmp (config_entries[index].key, key) == 0)
      break;
  if (index == config_count)
    {
      if (config_count == MAX_CONFIG_KEYS)
        return -1;
      config_count++;
    }
  strcpy (config_entries[index].key, key);
  strcpy (config_entries[index].value, value);
  return 0;
}

/* ~ expansion against $HOME, as the additionalDirectories example
   specifies: "~" alone is the home directory, "~/rest" joins it, and
   any other spelling stays literal. */
static int
expand_tilde (const char *path, char *output, size_t capacity, const char *home)
{
  const char *rest = NULL;

  if (path[0] == '~')
    {
      if (path[1] == 0)
        rest = "";
      else if (path[1] == '/')
        rest = path + 1;
    }
  if (rest == NULL)
    {
      if (strlen (path) >= capacity)
        return -1;
      strcpy (output, path);
      return 0;
    }
  if (home == NULL || home[0] == 0)
    return -1;
  if ((size_t)snprintf (output, capacity, "%s%s", home, rest) >= capacity)
    return -1;
  return 0;
}

/* One additionalDirectories entry: a string, tilde-expanded against
   $HOME, stored for roots_register to resolve. */
static int
store_directory (const cJSON *item, const char *path, const char *home)
{
  char expanded[MAX_CONFIG_VALUE];

  if (!cJSON_IsString (item))
    {
      fprintf (stderr, "error: every additionalDirectories entry in ~/.ai/settings.json must be a string\n");
      return -1;
    }
  if (config_directory_count == MAX_CONFIG_DIRECTORIES)
    {
      fprintf (stderr, "error: too many additionalDirectories entries in ~/.ai/settings.json (at most %d)\n",
               MAX_CONFIG_DIRECTORIES);
      return -1;
    }
  if (expand_tilde (path, expanded, sizeof (expanded), home) < 0)
    {
      fprintf (stderr, "error: additionalDirectories entry %s in ~/.ai/settings.json is too long or names ~ without HOME\n",
               path);
      return -1;
    }
  strcpy (config_directories[config_directory_count], expanded);
  config_directory_count++;
  return 0;
}

/* The permissions object: every member must be known, so a typo in a
   permission name is the same hard error a typo in a key is. */
static int
load_permissions (const cJSON *permissions, const char *home)
{
  const cJSON *member;

  cJSON_ArrayForEach (member, permissions)
    {
      if (strcmp (member->string, "additionalDirectories") == 0)
        {
          const cJSON *entry;

          if (!cJSON_IsArray (member))
            {
              fprintf (stderr, "error: additionalDirectories in ~/.ai/settings.json must be an array\n");
              return -1;
            }
          cJSON_ArrayForEach (entry, member)
            if (store_directory (entry, cJSON_GetStringValue (entry), home) < 0)
              return -1;
        }
      else
        {
          fprintf (stderr, "error: unknown permissions member %s in ~/.ai/settings.json\n", member->string);
          return -1;
        }
    }
  return 0;
}

/* The env object: every member must be a known environment key with a
   string value, so a typo inside env is the same hard error a
   top-level typo is. */
static int
load_env (const cJSON *env, const char *path)
{
  const cJSON *member;

  cJSON_ArrayForEach (member, env)
    {
      if (!config_known (member->string))
        {
          fprintf (stderr, "error: unknown key %s in env in %s\n", member->string, path);
          return -1;
        }
      if (!cJSON_IsString (member))
        {
          fprintf (stderr, "error: value for %s in env in %s must be a string\n", member->string, path);
          return -1;
        }
      if (strlen (cJSON_GetStringValue (member)) >= MAX_CONFIG_VALUE)
        {
          fprintf (stderr, "error: value for %s in env in %s is too long\n", member->string, path);
          return -1;
        }
      if (config_store (member->string, cJSON_GetStringValue (member)) < 0)
        {
          fprintf (stderr, "error: cannot store setting %s from %s\n", member->string, path);
          return -1;
        }
    }
  return 0;
}

/* The whole settings file, parsed with the vendored cJSON: the env
   object's strings land in the same store the legacy reader fills, so
   every validation and precedence rule downstream is unchanged.
   Duplicate keys keep the last one, the same way duplicate lines
   did. */
static int
load_settings (const char *path)
{
  const cJSON *item;
  const char *home = getenv ("HOME");
  char *text;
  struct stat info;
  FILE *file;
  cJSON *root;

  file = fopen (path, "rb");
  if (file == NULL)
    return 0; /* absent or unreadable: the environment and defaults stand */
  if (fstat (fileno (file), &info) != 0)
    {
      fclose (file);
      return 0;
    }
  if (!S_ISREG (info.st_mode))
    {
      fclose (file);
      return 0;
    }
  if (info.st_size > MAX_SETTINGS_FILE)
    {
      fclose (file);
      fprintf (stderr, "error: %s is too large to be a settings file\n", path);
      return -1;
    }
  text = malloc ((size_t)info.st_size + 1);
  if (text == NULL)
    {
      fclose (file);
      fprintf (stderr, "error: out of memory while reading %s\n", path);
      return -1;
    }
  if (fread (text, 1, (size_t)info.st_size, file) != (size_t)info.st_size)
    {
      free (text);
      fclose (file);
      fprintf (stderr, "error: cannot read %s\n", path);
      return -1;
    }
  text[info.st_size] = 0;
  fclose (file);
  /* require_null_terminated rejects trailing garbage: a file that
     stops parsing early is malformed, not half-read. */
  root = cJSON_ParseWithOpts (text, NULL, 1);
  free (text);
  if (root == NULL)
    {
      fprintf (stderr, "error: malformed JSON in %s\n", path);
      return -1;
    }
  if (!cJSON_IsObject (root))
    {
      fprintf (stderr, "error: %s must hold a JSON object of settings keys\n", path);
      cJSON_Delete (root);
      return -1;
    }
  cJSON_ArrayForEach (item, root)
    {
      if (strcmp (item->string, "env") == 0)
        {
          if (!cJSON_IsObject (item))
            {
              fprintf (stderr, "error: env in %s must be an object\n", path);
              cJSON_Delete (root);
              return -1;
            }
          if (load_env (item, path) < 0)
            {
              cJSON_Delete (root);
              return -1;
            }
          continue;
        }
      if (strcmp (item->string, "permissions") == 0)
        {
          if (!cJSON_IsObject (item))
            {
              fprintf (stderr, "error: permissions in %s must be an object\n", path);
              cJSON_Delete (root);
              return -1;
            }
          if (load_permissions (item, home) < 0)
            {
              cJSON_Delete (root);
              return -1;
            }
          continue;
        }
      if (config_known (item->string))
        {
          fprintf (stderr, "error: %s must move under \"env\" in %s\n", item->string, path);
          cJSON_Delete (root);
          return -1;
        }
      fprintf (stderr, "error: unknown key %s in %s\n", item->string, path);
      cJSON_Delete (root);
      return -1;
    }
  cJSON_Delete (root);
  return 1;
}

/* The file can carry the API key in plaintext; say so when the
   permissions let others read it. The empty value the scaffold writes
   carries no key, so only a non-empty one warns. */
static void
warn_if_key_readable (const char *path)
{
  const char *key = config_value ("AI_API_KEY");
  struct stat info;

  if (key == NULL || key[0] == 0 || getenv ("AI_API_KEY") != NULL)
    return;
  if (stat (path, &info) == 0 && (info.st_mode & (S_IRGRP | S_IROTH)) != 0)
    fprintf (stderr, "warning: %s is group- or world-readable and holds the API key; chmod 600 it\n", path);
}

/* The legacy ~/.ai/config reader: KEY=VALUE lines with # comments,
   kept verbatim for the upgrade path. */
static int
load_legacy (const char *path)
{
  char line[1024];
  FILE *file;

  file = fopen (path, "r");
  if (file == NULL)
    return 0;
  fprintf (stderr, "note: reading the legacy ~/.ai/config; the settings now live in ~/.ai/settings.json — "
                   "move them there (an env object of the same keys, permissions.additionalDirectories "
                   "lists extra directories)\n");
  while (fgets (line, sizeof (line), file) != NULL)
    {
      char *equals;

      trim_spaces (line);
      if (line[0] == 0 || line[0] == '#')
        continue;
      equals = strchr (line, '=');
      if (equals == NULL)
        {
          fprintf (stderr, "error: malformed line in ~/.ai/config: %s\n", line);
          fclose (file);
          return -1;
        }
      *equals = 0;
      trim_spaces (line);
      trim_spaces (equals + 1);
      strip_quotes (equals + 1);
      if (!config_known (line) || strlen (line) >= sizeof (config_entries[0].key))
        {
          fprintf (stderr, "error: unknown key %s in ~/.ai/config\n", line);
          fclose (file);
          return -1;
        }
      if (strlen (equals + 1) >= MAX_CONFIG_VALUE)
        {
          fprintf (stderr, "error: value for %s in ~/.ai/config is too long\n", line);
          fclose (file);
          return -1;
        }
      if (config_store (line, equals + 1) < 0)
        {
          fprintf (stderr, "error: cannot store setting %s from ~/.ai/config\n", line);
          fclose (file);
          return -1;
        }
    }
  fclose (file);
  warn_if_key_readable (path);
  return 0;
}

int
config_load (void)
{
  const char *home = getenv ("HOME");
  char settings[PATH_MAX];
  char legacy[PATH_MAX];
  int loaded;

  if (home == NULL || home[0] == 0)
    return 0;
  if (snprintf (settings, sizeof (settings), "%s/.ai/settings.json", home) >= (int)sizeof (settings)
      || snprintf (legacy, sizeof (legacy), "%s/.ai/config", home) >= (int)sizeof (legacy))
    return 0;
  loaded = load_settings (settings);
  if (loaded != 0)
    {
      if (loaded > 0)
        warn_if_key_readable (settings);
      return loaded < 0 ? -1 : 0;
    }
  return load_legacy (legacy);
}

int
config_init (void)
{
  const char *home = getenv ("HOME");
  char directory[PATH_MAX];
  char path[PATH_MAX];
  FILE *file;
  int fd;

  if (home == NULL || home[0] == 0)
    {
      fprintf (stderr, "error: HOME is not set; cannot create ~/.ai/settings.json\n");
      return -1;
    }
  if (snprintf (directory, sizeof (directory), "%s/.ai", home) >= (int)sizeof (directory)
      || snprintf (path, sizeof (path), "%s/.ai/settings.json", home) >= (int)sizeof (path))
    {
      fprintf (stderr, "error: HOME is too long for ~/.ai/settings.json\n");
      return -1;
    }
  if (mkdir (directory, 0700) < 0 && errno != EEXIST)
    {
      fprintf (stderr, "error: cannot create %s: %s\n", directory, strerror (errno));
      return -1;
    }
  /* O_EXCL refuses to clobber an existing file; the 0600 mode applies
     at creation, so the file that may hold the API key starts private. */
  fd = open (path, O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0)
    {
      if (errno == EEXIST)
        fprintf (stderr, "error: %s already exists; not overwriting\n", path);
      else
        fprintf (stderr, "error: cannot create %s: %s\n", path, strerror (errno));
      return -1;
    }
  file = fdopen (fd, "w");
  if (file == NULL)
    {
      close (fd);
      fprintf (stderr, "error: cannot create %s: %s\n", path, strerror (errno));
      return -1;
    }
  if (fputs (config_template, file) < 0 || fclose (file) < 0)
    {
      fprintf (stderr, "error: cannot write %s: %s\n", path, strerror (errno));
      return -1;
    }
  printf ("wrote %s (mode 600); edit it to change defaults; the environment and flags still override\n", path);
  return 0;
}
