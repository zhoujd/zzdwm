/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _XOPEN_SOURCE 600

#include <string.h>
#include <unistd.h>

#include "execpath.h"

/* readlink returns the exact buffer size on truncation and cannot
   distinguish that from a perfect fit, so a path that long is rejected
   outright rather than risked — truncation could land right after a
   '/', where a strcpy of "ai" would run past the end of the buffer.
   There is no PATH fallback: execv does not search PATH, and a PATH
   hit could pair this TUI with a stale or different backend when the
   sibling resolution exists to keep the pair in lockstep. The
   capacity floor keeps the size arithmetic total: a buffer too small
   for "ai" — zero included, whose subtraction would wrap — is the
   same refusal. */
const char *
agent_executable_path (const char *link, char *buffer, size_t capacity)
{
  ssize_t length;
  char *slash;

  if (capacity < sizeof ("ai"))
    return NULL;
  length = readlink (link, buffer, capacity - 1);
  if (length < 0 || length == (ssize_t) (capacity - 1))
    return NULL;
  buffer[length] = 0;
  slash = strrchr (buffer, '/');
  if (slash == NULL)
    return NULL;
  if (capacity - (size_t) (slash + 1 - buffer) < sizeof ("ai"))
    return NULL;
  strcpy (slash + 1, "ai");
  return buffer;
}
