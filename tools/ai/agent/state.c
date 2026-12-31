/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <string.h>

#include "state.h"

volatile sig_atomic_t interrupted;
int esc_interrupted;
volatile sig_atomic_t agent_exit_status;
int one_shot;
int ui_mode;
bool full_access; /* Always default to secure mode */
int round_current;
int round_limit;
int wrapup_limit;
int wrapup_current;
int wrapup_notices;

/* The trust list: whole first words, one fixed slot each. Everything
   about it is session-scoped — plain storage, no allocation, no file. */
static char trusted_prefixes[TRUSTED_PREFIX_MAX][TRUSTED_PREFIX_LENGTH + 1];
static int trusted_prefixes_count;

int
trusted_prefix_count (void)
{
  return trusted_prefixes_count;
}

/* Slot holding word, or -1 when absent. */
int
trusted_prefix_find (const char *word)
{
  int index;

  for (index = 0; index < trusted_prefixes_count; index++)
    if (strcmp (trusted_prefixes[index], word) == 0)
      return index;
  return -1;
}

/* Re-adding a trusted word, an empty word, or one too long to store is
   a quiet no-op: the approval prompt simply appears again next time,
   nothing changes meaning under the human's hands. */
void
trusted_prefix_add (const char *word)
{
  size_t length = strlen (word);

  if (length == 0 || length > TRUSTED_PREFIX_LENGTH)
    return;
  if (trusted_prefix_find (word) >= 0)
    return;
  if (trusted_prefixes_count >= TRUSTED_PREFIX_MAX)
    return;
  memcpy (trusted_prefixes[trusted_prefixes_count], word, length + 1);
  trusted_prefixes_count++;
}

void
trusted_prefix_remove (const char *word)
{
  int index = trusted_prefix_find (word);

  if (index < 0)
    return;
  memmove (trusted_prefixes + index, trusted_prefixes + index + 1,
           (size_t) (trusted_prefixes_count - index - 1) * sizeof (trusted_prefixes[0]));
  trusted_prefixes_count--;
}

void
trusted_prefix_clear (void)
{
  trusted_prefixes_count = 0;
}

/* The matching rule: the command's first whitespace-delimited word
   equals a trusted entry, and the line is not compound — no ';', no '&'
   of any kind, no "||" anywhere, so trusting `grep` can never launder
   `rm`. Pipes stay allowed: a trusted `grep` may still feed `head`.
   Returns the matched word, or NULL when the command must prompt. */
const char *
trusted_prefix_matches (const char *command)
{
  const char *cursor = command;
  const char *word_start;
  const char *scan;
  size_t length = 0;
  int index;

  for (scan = command; *scan != 0; scan++)
    if (*scan == ';' || *scan == '&' || (*scan == '|' && scan[1] == '|'))
      return NULL;
  while (*cursor == ' ' || *cursor == '\t')
    cursor++;
  word_start = cursor;
  while (cursor[length] != 0 && cursor[length] != ' ' && cursor[length] != '\t'
         && length < TRUSTED_PREFIX_LENGTH)
    length++;
  /* A first word longer than any entry can never equal one. */
  if (length == 0 || (cursor[length] != 0 && cursor[length] != ' ' && cursor[length] != '\t'))
    return NULL;
  for (index = 0; index < trusted_prefixes_count; index++)
    if (strlen (trusted_prefixes[index]) == length
        && strncmp (trusted_prefixes[index], word_start, length) == 0)
      return trusted_prefixes[index];
  return NULL;
}
