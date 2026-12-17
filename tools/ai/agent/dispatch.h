/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_DISPATCH_H
#define AI_DISPATCH_H

#include <stddef.h>

#include "toolcall.h"

/* Tool-call orchestration: the per-tool handlers, the dispatch
   table, and the capture buffer live in dispatch.c. ai.c pushes the
   run configuration once at setup (dispatch_configure), mirrors the
   /ask toggle live (dispatch_set_ask_enabled), and reads the landed
   patch count for the wrap-up notice (dispatch_patches_applied,
   cleared per conversation by dispatch_reset_patches). */
void dispatch_configure (int timeout, int landlock, int subagent);
void dispatch_set_ask_enabled (int enabled);
void dispatch_reset_patches (void);
int dispatch_patches_applied (void);
int dispatch_tool_calls (ToolCall *calls, size_t call_count,
                         const char *workspace_root, const char *current_directory);

#endif /* AI_DISPATCH_H */
