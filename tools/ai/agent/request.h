/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_REQUEST_H
#define AI_REQUEST_H

#include <stddef.h>

/* Request assembly. build_request renders the next request body from
   the conversation and is registered with transport_set_request_builder
   at setup. The four context pins (skills, workspace, agents, memory)
   are public because ai.c's conversation_reset re-adds them on /new —
   the export.h precedent. The configuration seam mirrors dispatch.c's:
   every value settles in configure_environment and enter_workspace
   before setup_runtime calls request_configure, and the /model and
   /ask commands mirror live through request_set_model and
   request_set_ask_enabled. */

int add_skills_message (void);
int add_workspace_message (void);
int add_agents_message (void);
int add_memory_message (void);
int build_request (char *request, size_t capacity, size_t *length);

void request_configure (const char *model_value, const char *thinking_value,
                        int streaming, int subagent, int ask,
                        const char *workspace_root_value,
                        const char *current_directory_value);
void request_set_model (const char *model_value);
void request_set_ask_enabled (int enabled);
/* Mark the next built request as the wrap-up grace's toolless final
   reply: the builder omits the tools array and tool_choice. Set for one
   request only, by run_conversation_turn, and cleared at each turn's
   start. */
void request_set_final_reply (int enabled);

#endif /* AI_REQUEST_H */
