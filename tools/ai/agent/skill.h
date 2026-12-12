/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_SKILL_H
#define AI_SKILL_H

#include "def.h"

#define MAX_SKILL_NAME 64
#define MAX_SKILL_DESC 512
#define MAX_SKILL_BODY 4096
#define SKILLS_DIR ".agents/skills"

/* One skills-catalog entry: the name and description read from the
   SKILL.md frontmatter, the directory it was loaded from, and the base
   it lives under (the project's .agents/skills or the user's
   ~/.ai/skills). The catalog itself stays behind this module's
   lookups. */
typedef struct
{
  char name[MAX_SKILL_NAME];
  char description[MAX_SKILL_DESC];
  char directory[MAX_SKILL_NAME];
  char base[MAX_PATH];
} Skill;

/* Load the skills catalog: project skills from .agents/skills in the
   working directory, user skills from ~/.ai/skills, project entries
   winning on a duplicate name, sorted by name. A full budget prints a
   warning on stderr; nothing else reports. */
void skill_load_skills (void);

/* The skill whose name or directory matches `name`, or NULL. */
const Skill *skill_find (const char *name);

/* Catalog size and entry access (entries stay owned by the module;
   index order is the sorted load order). */
int skill_count (void);
const Skill *skill_at (int index);

#endif
