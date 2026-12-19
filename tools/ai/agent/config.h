/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_CONFIG_H
#define AI_CONFIG_H

/* Load the user-level settings once. ~/.ai/settings.json is the file:
   an env object holding the ten environment-name keys with string
   values that parse exactly as the old KEY=VALUE lines did, and a
   permissions object whose additionalDirectories array lists
   directories granted read-write outside the -C workspace, with ~
   expanded against $HOME. An unknown key at either level, an unknown
   permissions member, a non-string value, malformed JSON, an
   oversized value, or an oversized file is reported on stderr and
   returns -1; a known environment key at the top level is refused
   with a hint to move it under env. When the new file is absent but
   the legacy ~/.ai/config exists, the old KEY=VALUE file is read as
   before and a notice names the migration; a missing HOME or an
   unreadable file is not an error — the environment and defaults
   stand. */
int config_load (void);

/* Environment first, then the loaded file: the environment is
   per-invocation and outranks the durable setting. Returns NULL when
   neither carries the key. */
const char *config_value (const char *key);

/* The permissions.additionalDirectories list, tilde-expanded at parse:
   count first, then each path, NULL past the count. */
int config_additional_directory_count (void);
const char *config_additional_directory (int index);

/* Write ~/.ai/settings.json as a JSON template of every key with its
   live default and an empty permissions list, mode 600 inside a mode
   700 ~/.ai, so the file that may hold the API key is private by
   construction. Every default value equals the built-in default, so
   the fresh template changes no behavior. Prints where it wrote on
   stdout and returns 0. Returns -1 with a stderr message when HOME is
   unset, the path cannot be built or written, or the file already
   exists — an existing file is never overwritten. */
int config_init (void);

#endif
