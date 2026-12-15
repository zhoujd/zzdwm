/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_PROMPT_H
#define AI_PROMPT_H

#include "util.h"

/* Prompt assembly: the system prompt strings and the first-user-message
   builders. The module owns how attachment files and piped stdin are
   wrapped into the prompt (XML-tagged blocks, entity escaping, the
   context size cap) and in what order they precede the prompt text; the
   caller supplies the conversation text and the attachment list, since
   those live in ai.c's argument store. */

/* The system prompt and the one-shot addendum, seeded as the conversation's
   opening system messages. The ask addenda are separate strings so the
   caller concatenates them onto the base prompts only when ask_user is
   registered: no prompt sentence names a tool the run does not carry. */
const char *prompt_system (void);
const char *prompt_one_shot (void);
const char *prompt_ask_addendum (void);
const char *prompt_one_shot_ask_addendum (void);

/* Build the first user message into `buffer`. Each entry of `paths`
   (count of them) is wrapped as a <file> block ahead of the prompt; the
   one-shot variant also folds piped stdin in as a <stdin> block when
   one_shot_mode is set and stdin is not a terminal. Return 0, or -1 after
   printing an error line. */
int prompt_build_one_shot (const char *prompt, Buffer *buffer, const char *const *paths, int count,
                           int one_shot_mode);
int prompt_build_with_attachments (const char *prompt, Buffer *buffer, const char *const *paths, int count);

#endif
