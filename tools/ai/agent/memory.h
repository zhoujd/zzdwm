/* SPDX-License-Identifier: GPL-3.0-or-later */
/* memory.h - durable per-workspace memory for the AI agent. */

#ifndef MEMORY_H
#define MEMORY_H

#include <stddef.h>

/* Budgets the memory tool enforces on input, so an oversized fact fails
   as a tool error the model can see and retry, not as a silent
   truncation. */
#define MEMORY_MAX_NAME 64
#define MEMORY_MAX_DESCRIPTION 512
#define MEMORY_MAX_CONTENT 8192
#define MEMORY_MAX_FILES 128

/* The listing injected at conversation start stops here, so one bloated
   description cannot crowd out the rest of the context. */
#define MEMORY_LISTING_SIZE 4096

typedef struct
{
  char name[MEMORY_MAX_NAME + 1];
  char description[MEMORY_MAX_DESCRIPTION + 1];
} MemoryEntry;

void memory_load (void);
int memory_count (void);
const MemoryEntry *memory_at (int index);

/* The memory directory inside the session store, or NULL when the store
   cannot host one; no directory is created until the first save. */
const char *memory_directory (void);

/* One "- [name](name.md) — description" line per memory, capped at
   MEMORY_LISTING_SIZE; empty when no memory is saved. */
const char *memory_listing (void);

/* Apply one memory tool call's raw JSON arguments. action "save" takes
   name, description, and content; action "delete" takes name. Fills note
   with "saved <name>", "deleted <name>", or an "Error: ..." the model
   can act on; always returns 0 because the note is the only outcome. */
int memory_apply (const char *arguments, char *note, size_t note_capacity);

#endif /* MEMORY_H */
