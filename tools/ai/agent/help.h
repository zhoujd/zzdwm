/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_HELP_H
#define AI_HELP_H

#include <stdio.h>

/* Shared usage text. ai and ai tui accept almost the same options and
   read the same environment, so the strings live here once and cannot
   drift apart: print_common_options prints the grouped options one
   surface takes, print_env_help prints the environment block, and
   print_cli_help and print_tui_help wrap them with the surface-specific
   usage lines and exit-status or keys blocks. */

/* Surface selection for print_common_options. */
#define HELP_CLI 1
#define HELP_TUI 2

/* The grouped option list, skipping options the surface rejects. */
void print_common_options (FILE *stream, int surface);

/* The environment-variable block, identical on every surface. */
void print_env_help (FILE *stream);

/* The complete usage text for each surface. */
void print_cli_help (FILE *stream);
void print_tui_help (FILE *stream);

#endif
