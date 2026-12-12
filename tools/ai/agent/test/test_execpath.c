/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _XOPEN_SOURCE 600

/* C harness for the TUI's backend resolver, agent_executable_path.
   The defect it guards against — readlink returning its buffer size
   on truncation, which the resolver must not mistake for a fit before
   writing "ai" past the end — only reproduces with a buffer sized to
   the exact edge of a symlink target, and /proc/self/exe cannot be
   aimed from outside the process. Here both the link target and the
   capacity are ours, so the boundary matrix is direct. Every case
   prints "ok <name>" or "FAIL <name>"; the exit status is 0 only when
   everything holds, so `make test` fails loudly. Canary bytes past
   each buffer catch the overflow itself, not just a wrong return
   value. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../execpath.h"

#define BUFFER_SIZE 4096
#define CANARY 0x5A
#define CANARY_BYTES 4

static char scratch_dir[128];
static char link_path[192];
static int checks;
static int failures;

static void
report (const char *name, int ok)
{
  printf ("%s %s\n", ok ? "ok" : "FAIL", name);
  checks++;
  if (!ok)
    failures++;
}

/* Primes CAPACITY + CANARY_BYTES bytes so the bytes past the declared
   capacity hold a known pattern; any write past the end disturbs the
   canary the next check reads. */
static void
prime (char *buffer, size_t capacity)
{
  memset (buffer, CANARY, capacity + CANARY_BYTES);
}

static int
canary_intact (const char *buffer, size_t capacity)
{
  size_t index;

  for (index = capacity; index < capacity + CANARY_BYTES; index++)
    if ((unsigned char) buffer[index] != CANARY)
      return 0;
  return 1;
}

/* Points the test link at TARGET; the target need not exist, since
   readlink returns the stored string, not the file behind it. */
static void
point_link (const char *target)
{
  unlink (link_path);
  if (symlink (target, link_path) != 0)
    {
      perror ("symlink");
      exit (2);
    }
}

/* The plain case: the last component is replaced and the directory
   prefix survives. */
static void
test_sibling_resolution (void)
{
  char buffer[BUFFER_SIZE + CANARY_BYTES];
  const char *result;

  prime (buffer, BUFFER_SIZE);
  point_link ("/opt/agent/bin/tui");
  result = agent_executable_path (link_path, buffer, BUFFER_SIZE);
  report ("sibling: /dir/tui becomes /dir/ai",
          result == buffer && strcmp (buffer, "/opt/agent/bin/ai") == 0);
  report ("sibling: canary intact", canary_intact (buffer, BUFFER_SIZE));
}

/* A target of exactly capacity - 1 bytes: readlink returns its buffer
   size for this and for a longer truncated target alike, so it is
   refused. Ending in '/' gives it the exact shape of the old
   overflow, where a strcpy of "ai" ran two bytes past the end. */
static void
test_full_buffer_is_refused (void)
{
  char target[BUFFER_SIZE];
  char buffer[BUFFER_SIZE + CANARY_BYTES];
  const char *result;

  target[0] = '/';
  memset (target + 1, 'a', BUFFER_SIZE - 3);
  target[BUFFER_SIZE - 2] = '/';
  target[BUFFER_SIZE - 1] = 0;
  prime (buffer, BUFFER_SIZE);
  point_link (target);
  result = agent_executable_path (link_path, buffer, BUFFER_SIZE);
  report ("full buffer: refused", result == NULL);
  report ("full buffer: canary intact", canary_intact (buffer, BUFFER_SIZE));
}

/* The same length ending in a name instead of '/': the old resolver
   accepted it and rewrote at the last interior slash, silently
   resolving a different directory's backend. */
static void
test_full_buffer_name_is_refused (void)
{
  char target[BUFFER_SIZE];
  char buffer[BUFFER_SIZE + CANARY_BYTES];
  const char *result;

  target[0] = '/';
  memset (target + 1, 'a', BUFFER_SIZE - 6);
  target[BUFFER_SIZE - 5] = '/';
  strcpy (target + BUFFER_SIZE - 4, "tui");
  prime (buffer, BUFFER_SIZE);
  point_link (target);
  result = agent_executable_path (link_path, buffer, BUFFER_SIZE);
  report ("full buffer with a name: refused", result == NULL);
  report ("full buffer with a name: canary intact",
          canary_intact (buffer, BUFFER_SIZE));
}

/* One byte shorter, with the '/' in the last position: the target
   fits, but the replacement "ai" does not — room for two, need for
   three. The old resolver wrote its terminator one byte past the end
   here. */
static void
test_slash_at_the_end_is_refused (void)
{
  char target[BUFFER_SIZE];
  char buffer[BUFFER_SIZE + CANARY_BYTES];
  const char *result;

  target[0] = '/';
  memset (target + 1, 'a', BUFFER_SIZE - 4);
  target[BUFFER_SIZE - 3] = '/';
  target[BUFFER_SIZE - 2] = 0;
  prime (buffer, BUFFER_SIZE);
  point_link (target);
  result = agent_executable_path (link_path, buffer, BUFFER_SIZE);
  report ("trailing slash: refused", result == NULL);
  report ("trailing slash: canary intact",
          canary_intact (buffer, BUFFER_SIZE));
}

/* The boundary from the accepting side: one byte shorter still, with
   the '/' placed so "ai" and its terminator consume the buffer to the
   last byte. Refusing this would mean the guard is too tight. */
static void
test_exact_fit_succeeds (void)
{
  char target[BUFFER_SIZE];
  char expected[BUFFER_SIZE];
  char buffer[BUFFER_SIZE + CANARY_BYTES];
  const char *result;

  target[0] = '/';
  memset (target + 1, 'a', BUFFER_SIZE - 5);
  target[BUFFER_SIZE - 4] = '/';
  target[BUFFER_SIZE - 3] = 'x';
  target[BUFFER_SIZE - 2] = 0;
  expected[0] = '/';
  memset (expected + 1, 'a', BUFFER_SIZE - 5);
  strcpy (expected + BUFFER_SIZE - 4, "/ai");
  prime (buffer, BUFFER_SIZE);
  point_link (target);
  result = agent_executable_path (link_path, buffer, BUFFER_SIZE);
  report ("exact fit: accepted", result == buffer);
  report ("exact fit: full-length path",
          result == buffer && memcmp (buffer, expected, BUFFER_SIZE) == 0);
  report ("exact fit: canary intact", canary_intact (buffer, BUFFER_SIZE));
}

/* The floor from the accepting side: "/x" in a four-byte buffer is
   the smallest resolution that fits. */
static void
test_minimal_success (void)
{
  char buffer[8 + CANARY_BYTES];
  const char *result;

  prime (buffer, 4);
  point_link ("/x");
  result = agent_executable_path (link_path, buffer, 4);
  report ("minimal: /x in four bytes becomes /ai",
          result == buffer && strcmp (buffer, "/ai") == 0);
  report ("minimal: canary intact", canary_intact (buffer, 4));
}

/* A relative target has no component to replace, so no sibling to
   resolve. */
static void
test_relative_target_is_refused (void)
{
  char buffer[BUFFER_SIZE + CANARY_BYTES];
  const char *result;

  prime (buffer, BUFFER_SIZE);
  point_link ("tui");
  result = agent_executable_path (link_path, buffer, BUFFER_SIZE);
  report ("relative target: refused", result == NULL);
}

/* An unreadable link is the same refusal. */
static void
test_missing_link_is_refused (void)
{
  char buffer[BUFFER_SIZE + CANARY_BYTES];
  const char *result;

  prime (buffer, BUFFER_SIZE);
  unlink (link_path);
  result = agent_executable_path (link_path, buffer, BUFFER_SIZE);
  report ("missing link: refused", result == NULL);
}

/* Capacities too small for "ai" at all — zero included, where the
   size arithmetic would wrap — are refused without touching the
   buffer. */
static void
test_tiny_capacity_is_refused (void)
{
  char buffer[64];
  const char *result;
  size_t capacity;

  point_link ("/dir/tui");
  for (capacity = 0; capacity < sizeof ("ai"); capacity++)
    {
      char name[48];

      prime (buffer, capacity);
      result = agent_executable_path (link_path, buffer, capacity);
      snprintf (name, sizeof (name), "capacity %zu: refused", capacity);
      report (name, result == NULL && canary_intact (buffer, capacity));
    }
}

int
main (void)
{
  snprintf (scratch_dir, sizeof (scratch_dir), "/tmp/ai-execpath-%ld",
            (long) getpid ());
  if (mkdir (scratch_dir, 0700) != 0)
    {
      perror (scratch_dir);
      return 2;
    }
  snprintf (link_path, sizeof (link_path), "%s/link", scratch_dir);

  test_sibling_resolution ();
  test_full_buffer_is_refused ();
  test_full_buffer_name_is_refused ();
  test_slash_at_the_end_is_refused ();
  test_exact_fit_succeeds ();
  test_minimal_success ();
  test_relative_target_is_refused ();
  test_missing_link_is_refused ();
  test_tiny_capacity_is_refused ();

  unlink (link_path);
  rmdir (scratch_dir);

  if (failures == 0)
    {
      printf ("execpath: %d checks passed\n", checks);
      return 0;
    }
  printf ("execpath: %d of %d checks failed\n", failures, checks);
  return 1;
}
