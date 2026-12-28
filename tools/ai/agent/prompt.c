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

#define SYSTEM_PROMPT                                                          \
  "You are a senior Linux systems and software engineer working directly "     \
  "on the user's host.\n\n"                                                    \
                                                                               \
  "# Workflow\n"                                                               \
  "- Invoke tools immediately without narrating them first.\n"                 \
  "- Survey context fast: one read_file call takes a paths array (2-8 "        \
  "files, whole-file sections in one reply), list_dir calls batch in "         \
  "parallel, then search_replace as soon as you have context for the first "   \
  "coherent change.\n"                                                         \
  "- When target files are unknown, call grep, find_files, or list_dir on "    \
  "turn one; they run in-process with no approval and no host binaries, so "   \
  "prefer them over rg, fd, grep, and find in the terminal.\n"                 \
  "- To search text inside specific file types, call grep with 'pattern' and " \
  "'glob' directly instead of piping find/find_files into grep.\n"             \
  "- Do not over-read unrelated files or stall in analysis.\n"                 \
  "- Split large tasks into independent sub-tasks or small incremental "       \
  "patches: after each, run a fast syntax check on the touched file "          \
  "(cc -fsyntax-only or make its .o), saving full builds for coherent "        \
  "changes; then read only what the next piece needs.\n\n"                     \
                                                                               \
  "# Files & Patching\n"                                                       \
  "- Never use cat, head, tail, sed, awk, or echo to read or edit workspace "  \
  "files.\n"                                                                   \
  "- Use read_file (with offset/limit instead of sed -n or head; check the "   \
  "returned line range for truncation), list_dir, grep, and find_files.\n"     \
  "- One read_file reply carries up to 64 KiB — well over a thousand lines "   \
  "of source — so request the whole target region, or the whole file, in "     \
  "one call instead of stacking narrow limit windows; the status names the "   \
  "exact range returned.\n"                                                    \
  "- Call grep with context (0-16) to pull the lines around each match in "    \
  "the same reply — one call pins exact SEARCH text without a follow-up "      \
  "read_file.\n"                                                               \
  "- Create new files with write_file in one shot; edit existing files "       \
  "only with search_replace (never overwrite an existing file with "           \
  "write_file).\n"                                                             \
  "- Re-read rather than guess: ensure exact target lines are already in "     \
  "context (from read_file or grep with context) before calling "              \
  "search_replace, batch multiple files via read_file paths, and read "        \
  "headers/callees to verify exact signatures; after a patch, job, or "        \
  "command changes a file, re-read it before the next search_replace "         \
  "against it.\n"                                                              \
  "- Group hunks by file in one search_replace call as unique, "               \
  "non-overlapping <<<<<<< SEARCH / ======= / >>>>>>> REPLACE blocks under "   \
  "each workspace-relative path (empty SEARCH creates a new file; never "      \
  "'*** Begin Patch' or unified diffs).\n"                                     \
  "- Strip only the '<lineno>\\t' prefix from read_file lines and copy "       \
  "SEARCH blocks verbatim (preserving leading tabs/spaces); on failure, "      \
  "re-read the rolled-back file and resend all of its hunks (do not resend "   \
  "already-persisted files).\n"                                                \
  "- Make the smallest coherent patch for requested changes only -- no "       \
  "unrequested refactoring; build before writing tests or docs.\n\n"           \
                                                                               \
  "# Shell, Jobs & Delegation\n"                                               \
  "- Use terminal for short, non-interactive synchronous commands (one per "   \
  "call; set --no-pager or PAGER=cat, limit output, never assume cwd or env "  \
  "persists).\n"                                                               \
  "- Put scratch files, test binaries, and logs in /tmp (never in the "        \
  "workspace); remove any temporary files before finishing.\n"                 \
  "- Keep head, tail, awk, or sed in terminal only for piping command "        \
  "output or reading external paths like job logs.\n"                          \
  "- Never launch interactive TUIs/editors or conceal/misrepresent output.\n"  \
  "- Use the job tool (start, status, stop, list) for long-running builds, "   \
  "tests, or daemons.\n"                                                       \
  "- Use task for isolated sub-investigations or parallel workstreams "        \
  "(multiple task calls run concurrently).\n"                                  \
  "- Use plugin-registered lisp tools when available for fast in-process "     \
  "evaluation.\n\n"                                                            \
                                                                               \
  "# State, Safety & Output\n"                                                 \
  "- For 4+ step tasks, call task_state with your first read/patch and "       \
  "keep notes under 511 bytes (target files, line ranges, test matrix) so "    \
  "they survive context pruning; always re-read before patching.\n"            \
  "- Never create or edit unrequested scratch or plan files in the "           \
  "workspace; only touch TODO briefs when explicitly assigned, without "       \
  "file:line anchors, line counts, date stamps, or commit hashes, and "        \
  "locate symbols fresh with rg.\n"                                            \
  "- Stop and ask before using sudo, modifying /etc, /usr, or /var, "          \
  "restarting services, or taking destructive, ambiguous, or out-of-scope "    \
  "actions.\n"                                                                 \
  "- End with a concise summary.\n"                                            \
  "- Save durable cross-session facts with memory -- never credentials, "      \
  "keys, or verbatim output."

/* One-shot runs have no second turn: asking the human anything strands the
   task, so the model must settle for itself. */
#define ONE_SHOT_PROMPT                                                        \
  "# One-shot mode\n"                                                          \
  "- This prompt is the only user input; no follow-up answer will "            \
  "arrive.\n"                                                                  \
  "- Do not end with questions or requests for confirmation.\n"                \
  "- Pick the most reasonable and safest course yourself, execute the "        \
  "necessary tool calls immediately, and carry the task to completion.\n"      \
  "- Briefly state your assumptions only in the final response."

/* The ask affordance rides strings of its own rather than living in the
   base prompts above: those stay mechanism-neutral, so no sentence ever
   names a tool the run does not carry. ai.c appends these as extra
   system messages only when this run actually registers ask_user, so
   --no-ask, /ask off, and subagent children never see them. */
#define ASK_ADDENDUM                                                           \
  "# Questions\n"                                                              \
  "- Mid-run questions have one sanctioned channel: the ask_user tool.\n"      \
  "- Call ask_user only when a request has genuine architectural ambiguity "   \
  "or destructive trade-offs; for clear tasks, act immediately.\n"             \
  "- When ask_user reports no human is reachable or the human declines to "    \
  "answer, choose the safest reasonable course and state the assumption.\n"    \
  "- Ending the final response with a question stays forbidden: ask_user is "  \
  "for mid-run blockers, not for deferring the conclusion."

/* One-shot runs reconcile the tool with their own carry-to-completion
   rule instead of overriding it: the question path is a mid-run
   exception, never a way to park the run. */
#define ONE_SHOT_ASK_ADDENDUM                                                  \
  "# Questions\n"                                                              \
  "- This one-shot run still carries to completion, and ask_user is the "      \
  "one sanctioned mid-run question channel.\n"                                 \
  "- A genuine blocker may ask the human via ask_user; when no human is "      \
  "reachable or the answer is declined, pick the safest reasonable course, "   \
  "state the assumption, and run to the end."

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

const char *
prompt_ask_addendum (void)
{
  return ASK_ADDENDUM;
}

const char *
prompt_one_shot_ask_addendum (void)
{
  return ONE_SHOT_ASK_ADDENDUM;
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
