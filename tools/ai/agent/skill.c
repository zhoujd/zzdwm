/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The skills catalog: SKILL.md frontmatter loaded from the project's
   .agents/skills and the user's ~/.ai/skills, project entries winning
   on a duplicate name, sorted by name. The system prompt advertises
   it, /skills lists it, /skill injects one entry's body. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "def.h"
#include "skill.h"
#include "util.h"

#define MAX_SKILLS 64

static Skill skills[MAX_SKILLS];
static int skill_total;

static void
copy_skill_field (char *destination, size_t capacity, char *value)
{
  trim_spaces (value);
  strip_quotes (value);
  /* %.*s rather than %s: the precision states the same bound as the size,
     so the compiler can see the copy cannot run past the field, which
     -Wformat-truncation under -Werror demands once inlining gives it
     concrete source and destination sizes. The output is identical either
     way; snprintf truncates and terminates in both forms. */
  snprintf (destination, capacity, "%.*s", (int)(capacity - 1), value);
}

static int
read_skill (const char *base, const char *directory)
{
  char path[MAX_PATH + MAX_SKILL_NAME + 16];
  char line[1024];
  Skill *skill;
  FILE *file;
  int frontmatter = 0;

  snprintf (path, sizeof (path), "%s/%s/SKILL.md", base, directory);
  file = fopen (path, "r");
  if (file == NULL)
    return -1;
  skill = &skills[skill_total];
  memset (skill, 0, sizeof (*skill));
  strncpy (skill->name, directory, sizeof (skill->name) - 1);
  strncpy (skill->directory, directory, sizeof (skill->directory) - 1);
  strncpy (skill->base, base, sizeof (skill->base) - 1);
  while (fgets (line, sizeof (line), file) != NULL)
    {
      trim_spaces (line);
      if (strcmp (line, "---") == 0)
        {
          if (frontmatter)
            break;
          frontmatter = 1;
          continue;
        }
      if (!frontmatter)
        continue;
      if (strncmp (line, "name:", 5) == 0)
        copy_skill_field (skill->name, sizeof (skill->name), line + 5);
      else if (strncmp (line, "description:", 12) == 0)
        copy_skill_field (skill->description, sizeof (skill->description), line + 12);
    }
  fclose (file);
  return 0;
}

/* Project skills load from .agents/skills in the working directory;
   user-level skills from ~/.ai/skills apply in every project. When
   both define the same skill the project wins: skip_known drops a
   global directory name that matches an already-loaded skill's name
   or directory. */
static int
skill_defined (const char *name)
{
  int index;

  for (index = 0; index < skill_total; index++)
    if (strcmp (skills[index].name, name) == 0 || strcmp (skills[index].directory, name) == 0)
      return 1;
  return 0;
}

/* Returns how many well-formed skills were skipped because the shared
   budget was already full; the caller reports that, so a silently
   missing skill cannot go unnoticed. */
static int
load_skills_from (const char *base, int skip_known)
{
  DIR *directory = opendir (base);
  struct dirent *entry;
  int skipped = 0;

  if (directory == NULL)
    return 0;
  while ((entry = readdir (directory)) != NULL)
    {
      if (entry->d_name[0] == '.')
        continue;
      if (strlen (entry->d_name) >= MAX_SKILL_NAME)
        continue;
      if (skip_known && skill_defined (entry->d_name))
        continue;
      if (skill_total >= MAX_SKILLS)
        {
          skipped++;
          continue;
        }
      if (read_skill (base, entry->d_name) == 0)
        skill_total++;
    }
  closedir (directory);
  return skipped;
}

void
skill_load_skills (void)
{
  const char *home = getenv ("HOME");
  char base[MAX_PATH];
  int skipped;
  int index;

  skipped = load_skills_from (SKILLS_DIR, 0);
  if (home != NULL && home[0] != 0)
    {
      if (snprintf (base, sizeof (base), "%s/.ai/skills", home) < (int)sizeof (base))
        skipped += load_skills_from (base, 1);
    }
  if (skipped > 0)
    fprintf (stderr, "warning: %d skill%s skipped; the budget is %d\n", skipped, skipped == 1 ? "" : "s",
             MAX_SKILLS);
  for (index = 1; index < skill_total; index++)
    {
      Skill key = skills[index];
      int sorted;

      for (sorted = index - 1; sorted >= 0 && strcmp (skills[sorted].name, key.name) > 0; sorted--)
        skills[sorted + 1] = skills[sorted];
      skills[sorted + 1] = key;
    }
}

const Skill *
skill_find (const char *name)
{
  int index;

  for (index = 0; index < skill_total; index++)
    if (strcmp (skills[index].name, name) == 0 || strcmp (skills[index].directory, name) == 0)
      return &skills[index];
  return NULL;
}

int
skill_count (void)
{
  return skill_total;
}

const Skill *
skill_at (int index)
{
  return &skills[index];
}
