/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_ROOTS_H
#define AI_ROOTS_H

#include <stddef.h>

/* The extra-directory grants: one registered list that every scope
   layer — the file-tools confine (tool.c), the lexical command filter
   (run.c), and Landlock (landlock.c) — reads, so the layers stay keyed
   on the same roots. Two are built in: /tmp read-write (the scratch
   space the prompt already directs the model to, granted no-exec by
   Landlock) and ~/.ai/projects read-only (the transcript and memory
   tree readable, writes refused). Operator grants — the --add-dir
   flags and the settings permissions.additionalDirectories list —
   register read-write, and only under -C, where a workspace scope
   exists to extend; without -C nothing is confined, so the grants
   would be noise and stay unregistered. */

/* Register the roots once, from startup after the -C realpath and
   before the workspace chdir: the built-ins always, the operator
   grants only when `scoped` is set, each realpath'd against the
   launch directory so a relative --add-dir means the launch shell's
   sibling, not the workspace's. An unresolvable or non-directory
   grant is a startup error, never a silent skip; a grant that
   duplicates an already-registered root is dropped. Returns 0, or -1
   with the message on stderr. */
int roots_register (int scoped);

/* The registered list, in registration order: built-ins first, then
   the settings grants, then the --add-dir grants. roots_path is the
   registered path; roots_read_write is 1 for read-write and 0 for
   read-only; roots_builtin is 1 for the two defaults, which Landlock
   grants through its own scratch and read rules instead of the
   workspace-level operator rule. */
int roots_count (void);
const char *roots_path (int index);
int roots_read_write (int index);
int roots_builtin (int index);

/* 1 when an operator grant (settings or --add-dir) widened the
   built-in pair, 0 when only the built-ins registered: the startup
   banner prints its extra-directories line only in the widened case,
   because the default banner's height is a visible budget — the TUI
   shows only the banner's tail, and an unconditional row would scroll
   the model/timeout line out of view. */
int roots_operator_granted (void);

/* Every registered root as one comma-separated list with its mode,
   for the startup banner — "/tmp (read-write), ~/.ai/projects
   (read-only)" — empty when nothing is registered. */
void roots_render (char *buffer, size_t capacity);

/* The granted-roots clause every scope refusal appends, the scope
   root first so the model sees the whole grant set in one place:
   "granted roots: <scope> (read-write), /tmp (read-write),
   ~/.ai/projects (read-only)". The scope root is always granted, so
   the clause is never empty. */
void roots_render_granted (char *buffer, size_t capacity, const char *scope_root);

#endif
