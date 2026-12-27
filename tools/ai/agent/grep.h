/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_GREP_H
#define AI_GREP_H

#include "tool.h"

/* The grep tool: one POSIX extended regex matched per line (folding
   with case_fold) over the walker and .gitignore engine from find.h.
   It takes a directory or a single file as `path`, skips hidden
   entries and symlinks, skips binary files whole, honors .gitignore
   inside a git repository, and caps its results like the other tools.
   `context` (0: none, clamped to MAX_GREP_CONTEXT) emits that many
   lines around each match — context rows share the path:line:text
   shape and a -- row separates disjoint groups, never counting as
   matches. With AI_SEARCH_ENGINE=external it may ride host rg
   instead — with the built-in walker as a silent fallback on any
   trouble, and always so when context is asked for: rg's -C stream
   would blur the match tallies the status reports. */
int tool_grep (const char *root, const char *path, const char *pattern, const char *glob, int case_fold,
               int context, ToolResult *result);

/* The `ai grep` command-line form of the same engine. */
int grep_main (int argc, char **argv);

#endif
