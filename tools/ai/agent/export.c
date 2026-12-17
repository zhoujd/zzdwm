/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "def.h"
#include "export.h"
#include "msg.h"
#include "session.h"
#include "util.h"

/* Capped copy for the export writer: snprintf ("%s") on a pointer the
   compiler cannot bound trips the fortified-build truncation warning,
   so this is a memcpy with its own cap. */
static void
export_copy_capped (char *destination, size_t capacity, const char *source)
{
  size_t length = strlen (source);

  if (length >= capacity)
    length = capacity - 1;
  memcpy (destination, source, length);
  destination[length] = 0;
}

/* Find the stored tool-role message answering one tool call: a result
   always follows the call it answers. The text lands in the caller's
   buffer because the parsed record is deleted before returning. */
static const char *
export_tool_result (const char *call_id, size_t start, char *buffer,
                    size_t capacity)
{
  size_t index;

  for (index = start; index < msg_count (); index++)
    {
      const Message *message = msg_at (index);
      cJSON *record;
      cJSON *id_item;
      int matched = 0;

      if (message->role != ROLE_TOOL)
        continue;
      record = cJSON_Parse (message->json);
      if (record == NULL)
        continue;
      id_item = cJSON_GetObjectItem (record, "tool_call_id");
      if (id_item != NULL && cJSON_IsString (id_item)
          && strcmp (id_item->valuestring, call_id) == 0)
        matched = 1;
      if (matched)
        {
          cJSON *content = cJSON_GetObjectItem (record, "content");

          if (cJSON_IsString (content))
            export_copy_capped (buffer, capacity, content->valuestring);
          else
            buffer[0] = 0;
          cJSON_Delete (record);
          return buffer;
        }
      cJSON_Delete (record);
    }
  return NULL;
}

/* /export [file]: write the live conversation as Markdown a human can
   read, share, or file in a ticket. Every message in the store is a
   JSON object, so each one is decoded with the embedded cJSON and
   printed as a ## section; a tool call becomes one fenced block with
   its result inside. An explicit path is used verbatim; otherwise the
   Markdown lands beside the transcript (in the store, or beside a
   --resume file) or in conversation.md when the run is ephemeral. */
void
export_conversation (const char *path_argument)
{
  char target[MAX_PATH];
  char result[MESSAGE_SIZE];
  const char *session = session_target ();
  FILE *file;
  size_t exported = 0;
  size_t exportable = 0;
  size_t index;

  /* The system prompt lives in the store as well, so "empty" means no
     exportable message rather than a bare msg_count check. */
  for (index = 0; index < msg_count (); index++)
    if (msg_at (index)->role != ROLE_SYSTEM)
      exportable++;
  if (exportable == 0)
    {
      print_formatted ("[export] nothing to export yet\n");
      return;
    }
  if (path_argument != NULL)
    export_copy_capped (target, sizeof (target), path_argument);
  else if (session[0] != 0)
    {
      char *dot;
      char *slash;
      size_t length;

      export_copy_capped (target, sizeof (target), session);
      dot = strrchr (target, '.');
      slash = strrchr (target, '/');
      length = strlen (target);
      if (dot != NULL && (slash == NULL || dot > slash))
        length = (size_t) (dot - target);
      if (length > sizeof (target) - 4)
        length = sizeof (target) - 4;
      memcpy (target + length, ".md", 4);
    }
  else
    snprintf (target, sizeof (target), "conversation.md");
  file = fopen (target, "w");
  if (file == NULL)
    {
      print_formatted ("[export] cannot write %s: %s\n", target,
                       strerror (errno));
      return;
    }
  fprintf (file, "# Conversation\n");
  for (index = 0; index < msg_count (); index++)
    {
      const Message *message = msg_at (index);
      cJSON *record;
      cJSON *content;

      if (message->role == ROLE_SYSTEM)
        continue;
      record = cJSON_Parse (message->json);
      if (record == NULL)
        continue;
      content = cJSON_GetObjectItem (record, "content");
      if (message->role == ROLE_USER)
        {
          fprintf (file, "\n## User\n\n");
          if (cJSON_IsString (content))
            fprintf (file, "%s\n", content->valuestring);
          exported++;
        }
      else if (message->role == ROLE_ASSISTANT
               || message->role == ROLE_ASSISTANT_TOOLS)
        {
          cJSON *calls = cJSON_GetObjectItem (record, "tool_calls");
          int call_count = (calls != NULL) ? cJSON_GetArraySize (calls) : 0;
          int call_index;

          fprintf (file, "\n## Assistant\n\n");
          if (cJSON_IsString (content) && content->valuestring[0] != 0)
            fprintf (file, "%s\n", content->valuestring);
          for (call_index = 0; call_index < call_count; call_index++)
            {
              cJSON *call = cJSON_GetArrayItem (calls, call_index);
              cJSON *function;
              cJSON *id_item;
              cJSON *name_item;
              cJSON *arguments_item;
              const char *name;
              const char *call_id;
              const char *arguments;
              const char *tool_result;

              if (call == NULL)
                continue;
              function = cJSON_GetObjectItem (call, "function");
              id_item = cJSON_GetObjectItem (call, "id");
              name_item = NULL;
              arguments_item = NULL;
              if (function != NULL)
                {
                  name_item = cJSON_GetObjectItem (function, "name");
                  arguments_item = cJSON_GetObjectItem (function, "arguments");
                }
              name = "tool";
              if (name_item != NULL && cJSON_IsString (name_item))
                name = name_item->valuestring;
              call_id = "";
              if (id_item != NULL && cJSON_IsString (id_item))
                call_id = id_item->valuestring;
              arguments = "{}";
              if (arguments_item != NULL && cJSON_IsString (arguments_item))
                arguments = arguments_item->valuestring;
              tool_result = NULL;
              if (call_id[0] != 0)
                tool_result = export_tool_result (call_id, index + 1, result,
                                                  sizeof (result));
              if (call_id[0] != 0)
                fprintf (file, "\n### %s %s\n\n```\n%s\n", name, call_id,
                         arguments);
              else
                fprintf (file, "\n### %s\n\n```\n%s\n", name, arguments);
              if (tool_result != NULL)
                {
                  fprintf (file, "---\n%s\n", tool_result);
                  exported++;
                }
              fprintf (file, "```\n");
            }
          exported++;
        }
      /* ROLE_TOOL results ride inside the fence of the call they
         answer, which the assistant loop above already pulled in. */
      cJSON_Delete (record);
    }
  if (fflush (file) != 0)
    {
      print_formatted ("[export] write to %s failed: %s\n", target,
                       strerror (errno));
      fclose (file);
      return;
    }
  fclose (file);
  print_formatted ("[export] wrote %zu messages to %s\n", exported, target);
}
