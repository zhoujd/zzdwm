/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_DISPATCH_H
#define AI_DISPATCH_H

#include <stddef.h>

#include "toolcall.h"

/* Tool-call orchestration: the per-tool handlers, the dispatch
   table, and the capture buffer live in dispatch.c. ai.c pushes the
   run configuration once at setup (dispatch_configure), mirrors the
   /ask toggle live (dispatch_set_ask_enabled), registers its
   line-aware steering drain so /btw lines queued mid-flight execute
   at the post-execution break (dispatch_set_steering_drain), and
   reads the landed patch count for the round-budget ladder
   (dispatch_patches_applied, cleared per conversation and per turn by
   dispatch_reset_patches) while setting the wrap-up window's gate
   flavor as the ladder enters, lifts, and clears it
   (dispatch_set_wrapup_window: 0 off, 1 the rescue gate refusing
   exploration until the first edit, 2 the closing gate refusing the
   mutating and shell tools). */
void dispatch_configure (int timeout, int landlock, int subagent);
void dispatch_set_ask_enabled (int enabled);

/* Where queued live steering joins the dispatch blob: ai.c's drain
   executes /btw command lines between requests and appends the rest. */
typedef int (*DispatchSteeringDrain) (char *steer, size_t capacity);
void dispatch_set_steering_drain (DispatchSteeringDrain drain);
void dispatch_reset_patches (void);
int dispatch_patches_applied (void);
void dispatch_set_wrapup_window (int mode);
int dispatch_tool_calls (ToolCall *calls, size_t call_count,
                         const char *workspace_root, const char *current_directory);

#endif /* AI_DISPATCH_H */
