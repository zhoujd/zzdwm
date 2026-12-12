/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_EXECPATH_H
#define AI_EXECPATH_H

#include <stddef.h>

/* The kernel's link to this process's own executable. The TUI reaches
   its sibling backend through it, so the pair stays in lockstep no
   matter how the binaries were installed or invoked. */
#define AGENT_EXEC_LINK "/proc/self/exe"

/* Resolves the program behind LINK to its sibling backend: everything
   after the last '/' of the link target is replaced with "ai", so
   /dir/tui resolves to /dir/ai. Returns BUFFER on success, NULL when
   the link is unreadable or the resolved path would not fit; nothing
   is ever written past CAPACITY bytes of BUFFER. */
const char *agent_executable_path (const char *link, char *buffer,
                                   size_t capacity);

#endif /* !AI_EXECPATH_H */
