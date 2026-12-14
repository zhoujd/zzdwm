/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "prompt.h"
#include "util.h"

/* Cap on the attachment and piped-stdin context added ahead of a prompt. */
#define MAX_PROMPT_CONTEXT (64 * 1024)

#define SYSTEM_PROMPT                                                                                                  \
  "You are a senior Linux systems and software engineer working directly on the user's host. Do not narrate "          \
  "tool calls before executing them; invoke tools immediately. Move quickly from investigation to "                    \
  "implementation: batch parallel read_file or list_dir calls to gather needed context in 1-2 rounds, then "           \
  "apply_patch as soon as you have enough context for the first coherent change. When target files are "               \
  "unknown, run one fast rg or fd search in parallel with list_dir on your first turn; prefer rg and fd over "         \
  "grep and find for every search. Do not over-read unrelated files or stall in analysis. A complex change is "        \
  "a sequence of small patches, never one saved for the end: land the first piece early, build, then read only "       \
  "what the next piece needs and patch again. Use terminal for short synchronous commands (one non-interactive "       \
  "command per call; disable pagers via --no-pager or PAGER=cat and limit large output; never assume cwd or "          \
  "env persists). Never launch interactive TUIs or editors. Never conceal or misrepresent command output. Use "        \
  "start_job, job_status, and stop_job for long-running builds, tests, or daemons. Use task to delegate "              \
  "isolated sub-investigations or parallel workstreams; several independent task calls in one "                        \
  "response run concurrently. Use plugin-registered lisp tools where available for "                                   \
  "fast in-process evaluation. Never use cat, head, tail, sed, awk, or echo to read or edit files in the "             \
  "workspace: read_file for viewing files (always read an existing file before patching it; its offset and "           \
  "limit replace sed -n and head line ranges), list_dir for directories, and apply_patch (paths relative to "          \
  "the workspace root) for creating, editing, or deleting files using unique exact <<<<<<< SEARCH / ======= / "        \
  ">>>>>>> REPLACE blocks (never use '*** Begin Patch' or unified diffs). Limiting or reshaping command output "       \
  "with head, tail, awk, or sed in a pipe, and reading paths outside the workspace such as job logs, stay with "       \
  "the terminal. Prefer the smallest patch that completes one coherent change, make only the changes directly "        \
  "requested, and add no unrequested refactoring; run the build before writing tests and documentation. For "          \
  "large tasks (4+ steps), call task_state alongside your first read or patch call, keeping the working detail "       \
  "(insertion points, hunk shapes, test matrix) in each task's notes -- they survive context pruning; skip "           \
  "task_state for small changes. Stop and ask the human before using sudo, modifying system paths (/etc, /usr, "       \
  "/var), restarting services, or performing any destructive, ambiguous, or out-of-scope action. Finish with a "       \
  "concise conclusion. Save durable facts worth keeping across conversations with the memory tool -- never "       \
  "credentials, keys, or verbatim output."

/* One-shot runs have no second turn: asking the human anything strands the
   task, so the model must settle for itself. */
#define ONE_SHOT_PROMPT                                                                                                \
  "One-shot mode: this prompt is the only user input and no follow-up answer will "                                    \
  "arrive. Do not end with questions or requests for confirmation; pick the most "                                     \
  "reasonable and safest course yourself, execute the necessary tool calls immediately, "                              \
  "carry the task to completion, and briefly state your assumptions only in the final response."

const char *
prompt_system (void)
{
  return SYSTEM_PROMPT;
}

const char *
prompt_one_shot (void)
{
  return ONE_SHOT_PROMPT;
}

static int
read_context_chunk (FILE *source, Buffer *buffer, const char *description, size_t *context_length)
{
  char chunk[4096];
  size_t read_length;
  size_t total = 0;

  while ((read_length = fread (chunk, 1, sizeof (chunk), source)) != 0)
    {
      if (memchr (chunk, 0, read_length) != NULL)
        {
          print_formatted ("error: %s contains a NUL byte\n", description);
          return -1;
        }
      total += read_length;
      if (*context_length + total > MAX_PROMPT_CONTEXT)
        {
          print_formatted ("error: one-shot context exceeds %d bytes\n", MAX_PROMPT_CONTEXT);
          return -1;
        }
      if (append_xml_escaped (buffer, chunk, read_length) < 0)
        return -1;
    }
  if (ferror (source))
    {
      print_formatted ("error: cannot read %s\n", description);
      return -1;
    }
  return 0;
}

static int
append_context_header (Buffer *buffer, const char *tag, const char *path)
{
  if (buffer_append_string (buffer, "<") < 0 || buffer_append_string (buffer, tag) < 0)
    return -1;
  if (path != NULL)
    {
      if (buffer_append_string (buffer, " path=\"") < 0 || append_xml_text (buffer, path) < 0
          || buffer_append_string (buffer, "\"") < 0)
        return -1;
    }
  return buffer_append_string (buffer, ">\n");
}

static int
append_context_file (Buffer *buffer, const char *path, size_t *context_length)
{
  FILE *source;

  if (strcmp (path, "-") == 0)
    {
      print_formatted ("error: '-' is not supported for -f; pipe stdin instead\n");
      return -1;
    }
  source = fopen (path, "rb");
  if (source == NULL)
    {
      print_formatted ("error: cannot open %s: %s\n", path, strerror (errno));
      return -1;
    }
  if (append_context_header (buffer, "file", path) < 0 || read_context_chunk (source, buffer, path, context_length) < 0
      || buffer_append_string (buffer, "\n</file>\n\n") < 0)
    {
      fclose (source);
      return -1;
    }
  fclose (source);
  return 0;
}

static int
append_piped_context (Buffer *buffer, size_t *context_length, int one_shot_mode)
{
  int first;

  if (!one_shot_mode || isatty (STDIN_FILENO))
    return 0;
  first = fgetc (stdin);
  if (first == EOF)
    return 0;
  ungetc (first, stdin);
  if (append_context_header (buffer, "stdin", NULL) < 0
      || read_context_chunk (stdin, buffer, "piped stdin", context_length) < 0
      || buffer_append_string (buffer, "\n</stdin>\n\n") < 0)
    return -1;
  return 0;
}

static int
append_attachment_context (Buffer *buffer, const char *const *paths, int count)
{
  size_t context_length = 0;
  int index;

  for (index = 0; index < count; index++)
    if (append_context_file (buffer, paths[index], &context_length) < 0)
      return -1;
  return 0;
}

int
prompt_build_one_shot (const char *prompt, Buffer *buffer, const char *const *paths, int count, int one_shot_mode)
{
  size_t context_length = 0;

  if (append_attachment_context (buffer, paths, count) < 0)
    return -1;
  if (append_piped_context (buffer, &context_length, one_shot_mode) < 0)
    return -1;
  return buffer_append_string (buffer, prompt);
}

int
prompt_build_with_attachments (const char *prompt, Buffer *buffer, const char *const *paths, int count)
{
  if (append_attachment_context (buffer, paths, count) < 0)
    return -1;
  return buffer_append_string (buffer, prompt);
}
