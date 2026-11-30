#ifndef AI_TOOLCALL_H
#define AI_TOOLCALL_H

#include <stddef.h>

#include "cJSON.h"
#include "tool.h"
#include "util.h"

/* Tool-call decoding and encoding, and the skills catalog the system
   prompt advertises. parse fills a ToolCall from one tool_calls array
   element exactly as the model issued it — a malformed call stays
   visible as a rejected call instead of being dropped or replaced. The
   append family records finished tool messages in the conversation and
   re-encodes a call's arguments as the JSON string the wire format
   nests inside the message JSON (the argument values are escaped for
   the argument object, then the whole argument text is escaped again
   for the enclosing message string). The skills table, the tool-call
   argument scratch buffer, and the parse rules are module-private.

   The skills loader reads .agents/skills in the working directory and
   ~/.ai/skills, project skills first (a duplicate name loses to the
   project's), and exposes the catalog through lookups rather than the
   table itself. */

/* Where a finished tool-role message lands: the sink receives the
   complete message JSON and its length. Registered once from ai_main;
   the two append functions build the JSON and hand it over. Returns 0,
   or -1 when the conversation cannot hold the message. */
typedef int (*ToolMessageSink) (const char *json, size_t length);
void toolcall_set_tool_message_sink (ToolMessageSink sink);

/* Parse one tool_calls array element into *call. Returns 0 with the
   call's supported/valid flags set (an unsupported name or malformed
   arguments still parse: `valid` stays 0 so the process loop rejects
   the call in the open), or -1 when the element is not shaped like a
   tool call at all (not an object, no function object, non-string
   arguments, unparsable argument JSON, or an oversized field). */
int toolcall_parse (const cJSON *tool_call, ToolCall *call);

/* Record a tool message carrying `content` (a NUL-terminated string)
   for the call. Returns 0, or -1 when the JSON or the message cannot
   fit. */
int toolcall_append_result (const ToolCall *call, const char *content);

/* Record a tool message carrying `prefix` followed by the first
   `output_length` bytes of `output` (not NUL-terminated). Returns 0,
   or -1 when the combined content or the JSON cannot fit. */
int toolcall_append_output (const ToolCall *call, const char *prefix, const char *output, size_t output_length);

/* Append the call's re-encoded arguments — a JSON string — to
   `buffer`, the wire-format nesting described above. Returns 0, or -1
   when the arguments cannot fit. */
int toolcall_append_call_arguments (Buffer *buffer, const ToolCall *call);

/* Load the skills catalog (project skills from .agents/skills, user
   skills from ~/.ai/skills, project wins on duplicates, sorted by
   name). A full budget prints a warning on stderr; nothing else
   reports. */
void toolcall_load_skills (void);

/* The skill whose name or directory matches `name`, or NULL. */
const Skill *toolcall_find_skill (const char *name);

/* Catalog size and entry access (entries stay owned by the module;
   index order is the sorted load order). */
int toolcall_skill_count (void);
const Skill *toolcall_skill_at (int index);

#endif
