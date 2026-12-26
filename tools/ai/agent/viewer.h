/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIEWER_H
#define VIEWER_H

#include <stdio.h>

/* Built-in read-only pager, extracted from editor.c: pages a file (or
   standard input for "-") with the editor's scrolling model, or hands
   the path to the AI_PAGER command when that environment is set. */

int viewer_main (int argc, char *argv[]);

#endif
