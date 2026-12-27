/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_FIND_H
#define AI_FIND_H

#include <stddef.h>
#include <time.h>

#include "tool.h"

/* The search walk never follows symlinks and never descends into
   hidden entries, so it stays inside the resolved root by construction
   and cannot loop. Two budgets bound it on huge trees: entries visited
   and output captured; either one tripping marks the result truncated
   so the status tells the model to narrow the search. The same state
   carries grep's tallies so the walkers stay parameter-lean. */
#define MAX_WALK_ENTRIES 20000
#define MAX_WALK_DEPTH 48

/* The .gitignore approximation rg and fd users expect: inside a git
   repository the walk skips ignored entries. Coverage is the honest
   subset — comments, blanks, "!" negation, trailing-slash dir-only
   patterns, anchoring (a slash inside the pattern names a path from the
   .gitignore's directory), basename-at-any-depth otherwise, last match
   wins with deeper files overriding shallower. Corner git syntax the
   matcher cannot express simply fails to match, so a miss always lands
   on the noisy side, where the model still sees the file, never on the
   silently-hidden side. ".git" is already excluded as a hidden entry;
   .git/info/exclude and the global excludes file are skipped on
   purpose, and outside a git repository no ignore rules apply at all.
   The parsing and matching live in find.c. */
typedef struct
{
  char *text;         /* body after "!", a trailing "/", and a leading "/" or star-star-slash come off */
  size_t base_length; /* strlen of the directory holding the .gitignore this came from */
  int negate;
  int dir_only;
  int anchored;       /* the pattern names a path, not just a basename */
} IgnorePattern;

typedef struct
{
  IgnorePattern *items;
  size_t count;
  size_t slots;
  size_t *marks; /* level starts: marks[level] .. next mark (or count) is one .gitignore file */
  size_t levels;
  size_t mark_slots;
} IgnoreState;

/* The ignore engine's lifecycle: a directory's .gitignore pushes one
   level (empty or not, so pushes and pops stay paired), the verdict
   for one child comes from every level with the last match winning,
   a level pops as the depth-first walk leaves its directory, and the
   root's whole repository chain — pushed by ignore_push_chain —
   releases at the end of the search. */
void ignore_release (IgnoreState *ignore);
void ignore_pop (IgnoreState *ignore);
void ignore_push_level (IgnoreState *ignore, const char *directory);
int ignore_matches (const IgnoreState *ignore, const char *child_absolute, const char *name, int is_dir);
int ignore_push_chain (IgnoreState *ignore, const char *absolute);

/* One search's shared state: the output window, the budgets, the
   tallies both walkers report, and the live ignore levels. The
   gitignore approximation: the chain pushed at the walk root stays
   live until ignore_release, while child levels pop as the
   depth-first walk leaves each directory. */
typedef struct
{
  size_t captured;
  size_t entries;
  int truncated;
  long matches;
  size_t files_matched;
  size_t searched;
  size_t binary_files;
  size_t found_files;
  size_t found_dirs;
  IgnoreState ignore;
  int ignore_active;
} WalkState;

/* The walker primitives both searches ride: one directory's
   non-hidden names sorted (malloc'd array of malloc'd names), the
   glob matcher, and the capped append that marks the walk truncated
   when the output window fills. */
char **sorted_walk_entries (const char *directory, size_t *count);
void free_walk_entries (char **names, size_t count);
int walk_append (WalkState *state, char *output, const char *text, size_t length);

/* The glob matcher both searches (and both external-engine row
   filters) ride instead of raw fnmatch: same glob semantics with
   {a,b} alternation added, bounded to 32 alternatives. A brace pair
   without a comma, an escaped brace, or an expansion past the bound
   reads literally, which is plain fnmatch behavior; the caller holds
   the empty-glob pass-through. The ignore engine does not come
   through here — git's ignore patterns have no brace syntax. */
int glob_matches (const char *glob, const char *path);

/* The optional external engines: AI_SEARCH_ENGINE=external opts a
   machine into the installed rg and fd. tool_set_search_timeout hands
   the dispatcher's command timeout down; search_engine_external reads
   the switch; locate_program resolves one name through PATH; and
   run_search_program forks and execs argv with `directory` as the
   child's working directory, handing every whole stdout row to the
   sink without its newline. It returns 0 when the program exited on
   its own (the exit status lands in *exit_status), 1 when the sink
   stopped the stream early (the capture cap; the child is killed and
   the partial body stands), and -1 on launch, timeout, or signal
   trouble, which sends the caller back to the built-in walker. A row
   longer than the row buffer is skipped and reported through
   *row_overflow so the caller can mark the result truncated. */
void tool_set_search_timeout (int seconds);

/* The deadline both external engines run under: now plus the command
   timeout the dispatcher handed down, or 0 when no bound applies. */
time_t search_deadline (void);
int search_engine_external (void);
int locate_program (const char *name, char *resolved, size_t capacity);
typedef int (*SearchRowSink) (const char *line, size_t length, void *context);
int run_search_program (char *const argv[], const char *directory, time_t deadline, SearchRowSink sink,
                        void *context, int *row_overflow, int *exit_status);

/* The find_files tool: one glob against each entry's path relative to
   the search root, with an optional file/dir type filter. It takes a
   directory or a single file as `path`, skips hidden entries and
   symlinks, honors .gitignore inside a git repository, and caps its
   results like the other tools. With AI_SEARCH_ENGINE=external it may
   ride host fd instead — with the built-in walker as a silent
   fallback on any trouble. */
int tool_find_files (const char *root, const char *path, const char *glob, int type_filter, ToolResult *result);

/* The `ai find` command-line form of the same engine. */
int find_main (int argc, char **argv);

#endif
