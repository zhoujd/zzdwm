/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <termios.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "def.h"
#include "tool.h"
#include "skill.h"
#include "msg.h"
#include "tasks.h"
#include "toolcall.h"
#include "landlock.h"
#include "memory.h"
#include "config.h"
#include "util.h"
#include "json.h"
#include "jobs.h"
#include "prompt.h"
#include "run.h"
#include "roots.h"
#include "session.h"
#include "export.h"
#include "steering.h"
#include "state.h"
#include "transport.h"
#include "cli.h"
#include "dispatch.h"
#include "find.h"
#include "request.h"
#include "editor.h"
#include "lisp.h"
#include "version.h"

#define DEFAULT_MODEL "glm-5.3"
#define DEFAULT_TOOL_ROUNDS 128
#define MAX_TOOL_ROUNDS 1024
/* Advisory wrap-up notices fire from this round on; 0 disables them. */
#define DEFAULT_WRAPUP_ROUNDS 16
#define MAX_INITIAL_PROMPT (384 * 1024)

static char model[MAX_MODEL] = DEFAULT_MODEL;
static int command_timeout = 600;
static char workspace_root[PATH_MAX];
static char current_directory[PATH_MAX];
static const char *attachment_paths[MAX_ATTACHMENTS];
/* -f paths point into argv and live for the whole run; /file and @
   paths come from the reused prompt buffer, so they are copied here. */
static char attachment_storage[MAX_ATTACHMENTS][MAX_PATH];
static int attachment_count;
static int max_tool_rounds = DEFAULT_TOOL_ROUNDS;
static int wrapup_rounds = DEFAULT_WRAPUP_ROUNDS;
/* reasoning_effort value sent with every request, or empty to let the
   model decide. The level is off, low, high, or max, taken from
   AI_THINKING or --think and matched case-insensitively; off is stored
   as none, which asks the model not to think at all. */
static char thinking_effort[8];
static int streaming_enabled = 1;
static int landlock_enabled = 1;
/* --no-shell analyst mode: no terminal or job tool, file tools and
   task_state only. Also forced onto TUI-mode subagents, whose approvals
   cannot be routed anywhere safe. */
/* Set in a delegated subagent (AI_SUBAGENT=1 in the environment): the
   task tool is not registered and transcripts stay off, so delegation
   never nests and never writes a second session file. */
static int subagent_depth;
/* The human-in-the-loop gate. Two independent switches consult it at
   schema assembly and prompt attachment: --no-ask, the startup escape
   hatch (the answer read has no timeout by design, so a tty-attached
   unattended run needs one), and /ask, the live toggle. The model never
   sees the tool or a prompt sentence naming it unless a human is
   actually reachable on the channel. */
static int ask_user_enabled = 1;

static struct termios original_terminal;
static int terminal_state_saved;

static void
restore_terminal_state (void)
{
  if (terminal_state_saved)
    tcsetattr (STDIN_FILENO, TCSANOW, &original_terminal);
}

static void
on_signal (int signal_number)
{
  interrupted = 1;
  if (agent_exit_status == EXIT_SUCCESS)
    agent_exit_status = signal_number == SIGINT ? EXIT_CANCELLED : EXIT_FAILURE;
}

static int
hide_control_characters (void)
{
  struct termios terminal;

  if (!isatty (STDIN_FILENO) || tcgetattr (STDIN_FILENO, &original_terminal) != 0)
    return 0;
  terminal = original_terminal;
  terminal.c_lflag &= ~ECHOCTL;
  if (tcsetattr (STDIN_FILENO, TCSANOW, &terminal) != 0)
    return 0;
  terminal_state_saved = 1;
  return atexit (restore_terminal_state);
}

/* Handed to the editor so its blocking read aborts on a SIGINT that
   landed before the read instead of waiting for the next keypress. */
static int
interrupt_is_pending (void)
{
  return interrupted;
}

static void
handle_skill_command (char *name)
{
  char path[MAX_PATH + MAX_SKILL_NAME + 16];
  char body[MAX_SKILL_BODY + 16];
  const Skill *skill;
  FILE *file;
  size_t length;

  trim_spaces (name);
  skill = skill_find (name);
  if (skill == NULL)
    {
      print_formatted ("error: unknown skill; /skills lists them\n");
      return;
    }
  snprintf (path, sizeof (path), "%s/%s/SKILL.md", skill->base, skill->directory);
  file = fopen (path, "r");
  if (file == NULL)
    {
      print_formatted ("error: cannot open %s\n", path);
      return;
    }
  length = fread (body, 1, MAX_SKILL_BODY, file);
  fclose (file);
  body[length] = 0;
  if (length == MAX_SKILL_BODY)
    snprintf (body + length, sizeof (body) - length, "...[truncated]");
  if (msg_add_text ("system", body, 1) < 0)
    {
      print_formatted ("error: skill cannot fit in the conversation\n");
      return;
    }
  print_formatted ("[skill] %s added to the context\n", skill->name);
}

/* /file <path> and @ <path> attach a text file to the next prompt, the
   interactive counterpart of -f: the same machinery reads the file into
   the request when the next prompt is submitted, then the queue
   empties. The file is opened here so a typo is an error message, not
   a broken request later. */
static void
handle_file_command (char *path)
{
  FILE *file;
  char expanded[MAX_PATH];
  char *slot;

  trim_spaces (path);
  if (path[0] == 0)
    {
      print_formatted ("usage: /file <path> or @ <path> attaches the file to the next prompt\n");
      return;
    }
  /* No shell sits between the REPL and this path, so expand a leading
     tilde here the way the shell would for a -f argument. */
  if (path[0] == '~' && (path[1] == 0 || path[1] == '/'))
    {
      const char *home = getenv ("HOME");

      if (home == NULL || home[0] == 0)
        {
          print_formatted ("error: cannot expand ~: HOME is not set\n");
          return;
        }
      if (snprintf (expanded, sizeof (expanded), "%s%s", home, path + 1)
          >= (int) sizeof (expanded))
        {
          print_formatted ("error: file path must be shorter than %zu bytes\n",
                           sizeof (expanded));
          return;
        }
      path = expanded;
    }
  if (attachment_count == MAX_ATTACHMENTS)
    {
      print_formatted ("error: at most %d files may be attached\n", MAX_ATTACHMENTS);
      return;
    }
  if (strlen (path) >= sizeof (attachment_storage[attachment_count]))
    {
      print_formatted ("error: file path must be shorter than %zu bytes\n",
                       sizeof (attachment_storage[attachment_count]));
      return;
    }
  file = fopen (path, "rb");
  if (file == NULL)
    {
      print_formatted ("error: cannot open %s: %s\n", path, strerror (errno));
      return;
    }
  fclose (file);
  slot = attachment_storage[attachment_count];
  memcpy (slot, path, strlen (path) + 1);
  attachment_paths[attachment_count] = slot;
  attachment_count++;
  print_formatted ("[file] %s attached to the next prompt\n", path);
}

static void
conversation_reset (void)
{
  /* One durable-memory scan per process: the injected listing, /memory,
     and the tool all read this cache, and a fresh process rescans.  Called
     after enter_workspace, so the store is keyed to the workspace root
     rather than the directory the process started in. */
  memory_load ();
  msg_clear ();
  dispatch_reset_patches ();
  if (msg_add_text ("system", prompt_system (), 1) < 0 || add_workspace_message () < 0
      || add_agents_message () < 0
      /* One-shot runs and the task-tool children they spawn learn the mode
         here; interactive conversations never do. */
      || (one_shot && msg_add_text ("system", prompt_one_shot (), 1) < 0)
      /* The ask_user addendum rides tool presence: no prompt sentence may
         name a tool the run does not carry, so --no-ask, /ask off, and
         every subagent strip it along with the schema entry. */
      || (!cli_no_ask () && !subagent_depth && ask_user_enabled
          && msg_add_text ("system", prompt_ask_addendum (), 1) < 0)
      || (one_shot && !cli_no_ask () && !subagent_depth && ask_user_enabled
          && msg_add_text ("system", prompt_one_shot_ask_addendum (), 1) < 0)
      || add_skills_message () < 0
      || add_memory_message () < 0)
    {
      print_formatted ("error: unable to initialize conversation\n");
      exit (1);
    }
}

static int
parse_positive_integer (const char *text, int maximum)
{
  char *end;
  long value;
  int conversion_error;

  errno = 0;
  value = strtol (text, &end, 10);
  conversion_error = errno == ERANGE;
  if (conversion_error || end == text || *end != 0 || value <= 0 || value > maximum)
    return -1;
  return (int)value;
}

static int
configure_environment (void)
{
  const char *value;
  const char *selected_key;
  int timeout;

  if (config_load () < 0)
    return -1;

  value = config_value ("AI_API_URL");
  if (value == NULL)
    value = DEFAULT_ENDPOINT;
  if (transport_configure_endpoint (value) < 0)
    return -1;
  value = config_value ("AI_MODEL");
  if (value != NULL && cli_model_override () == NULL)
    {
      if (value[0] == 0 || strlen (value) >= sizeof (model))
        {
          print_formatted ("error: AI_MODEL is invalid\n");
          return -1;
        }
      strcpy (model, value);
    }
  if (cli_model_override () != NULL)
    strcpy (model, cli_model_override ());
  msg_set_model (model);
  selected_key = config_value ("AI_API_KEY");
  if (selected_key == NULL)
    selected_key = getenv ("OPENAI_API_KEY");
  if (selected_key != NULL && transport_set_api_key (selected_key) < 0)
    return -1;
  value = config_value ("AI_TIMEOUT_SECONDS");
  if (value != NULL)
    {
      timeout = parse_positive_integer (value, MAX_TIMEOUT);
      if (timeout < 0)
        {
          print_formatted ("error: AI_TIMEOUT_SECONDS is invalid\n");
          return -1;
        }
      transport_set_timeout (timeout);
    }
  value = config_value ("AI_COMMAND_TIMEOUT_SECONDS");
  if (value != NULL)
    {
      timeout = parse_positive_integer (value, MAX_TIMEOUT);
      if (timeout < 0)
        {
          print_formatted ("error: AI_COMMAND_TIMEOUT_SECONDS is invalid\n");
          return -1;
        }
      command_timeout = timeout;
    }
  if (cli_timeout_override () >= 0)
    command_timeout = cli_timeout_override ();
  run_set_timeout (command_timeout);
  value = config_value ("AI_TOOL_ROUNDS");
  if (value != NULL)
    {
      timeout = parse_positive_integer (value, MAX_TOOL_ROUNDS);
      if (timeout < 0)
        {
          print_formatted ("error: AI_TOOL_ROUNDS is invalid\n");
          return -1;
        }
      max_tool_rounds = timeout;
    }
  value = config_value ("AI_WRAPUP_ROUNDS");
  if (value != NULL && value[0] != 0)
    {
      /* Unlike the round limit, 0 is a real value here: it turns the
         advisory notices off, so the parse cannot reuse the
         strictly-positive helper. */
      char *end;
      long rounds;

      errno = 0;
      rounds = strtol (value, &end, 10);
      if (errno == ERANGE || end == value || *end != 0 || rounds < 0 || rounds > MAX_TOOL_ROUNDS)
        {
          print_formatted ("error: AI_WRAPUP_ROUNDS is invalid\n");
          return -1;
        }
      wrapup_rounds = (int)rounds;
    }
  value = config_value ("AI_THINKING");
  if (value != NULL && value[0] != 0 && cli_think_override () == NULL)
    {
      const char *level = cli_thinking_level (value);

      if (level == NULL)
        {
          print_formatted ("error: AI_THINKING is invalid (off, low, high, or max)\n");
          return -1;
        }
      strcpy (thinking_effort, level);
    }
  if (cli_think_override () != NULL)
    strcpy (thinking_effort, cli_think_override ());
  value = config_value ("AI_STREAM");
  if (value != NULL)
    streaming_enabled = strcmp (value, "0") != 0;
  value = config_value ("AI_LANDLOCK");
  if (value != NULL)
    landlock_enabled = strcmp (value, "0") != 0;
  run_set_landlock (landlock_enabled);
  subagent_depth = getenv ("AI_SUBAGENT") != NULL;
  return 0;
}

static int
add_assistant_response (const char *content, const ToolCall *calls, size_t call_count)
{
  char json[MESSAGE_SIZE];
  Buffer buffer = { json, sizeof (json), 0 };
  size_t index;

  if (buffer_append_string (&buffer, "{\"role\":\"assistant\",\"content\":") < 0
      || (content[0] != 0 && append_json_text (&buffer, content) < 0)
      || (content[0] == 0 && buffer_append_string (&buffer, "null") < 0))
    return -1;
  if (call_count != 0)
    {
      if (buffer_append_string (&buffer, ",\"tool_calls\":[") < 0)
        return -1;
      for (index = 0; index < call_count; index++)
        {
          if (index != 0 && buffer_append_string (&buffer, ",") < 0)
            return -1;
          if (buffer_append_string (&buffer, "{\"type\":\"function\",\"id\":") < 0
              || append_json_text (&buffer, calls[index].id) < 0
              || buffer_append_string (&buffer, ",\"function\":{\"name\":") < 0
              || append_json_text (&buffer, calls[index].name) < 0
              || buffer_append_string (&buffer, ",\"arguments\":") < 0
              || toolcall_append_call_arguments (&buffer, &calls[index]) < 0
              || buffer_append_string (&buffer, "}}") < 0)
            return -1;
        }
      if (buffer_append_string (&buffer, "]") < 0)
        return -1;
    }
  if (buffer_append_string (&buffer, "}") < 0)
    return -1;
  return msg_add (json, buffer.length, call_count != 0 ? ROLE_ASSISTANT_TOOLS : ROLE_ASSISTANT);
}

/* /btw asks the model one side question without touching the running
   conversation. The request is self-contained like the compaction
   fold - the session's model name, a system note that no history is
   attached, and the question as the only user turn - and it rides the
   same buffered single-shot post, so nothing streams and no
   live-input state moves. Neither the question nor the answer ever
   reaches messages[]: the transcript, the next request, and /export
   stay exactly as they were, and only the usage counters record the
   round. The CLI --btw flag reuses this handler for its whole run, so
   the outcome travels back: 0 once the answer is printed,
   EXIT_CANCELLED when ESC cancelled the wait (the -e one-shot
   contract exits 130 there too), -1 on a failed request or reply. */
static int
handle_btw_command (char *question)
{
  /* Twice the prompt buffer covers the question with its JSON escapes;
     a longer one fails the build below instead of overflowing. */
  static char body[2 * MAX_INITIAL_PROMPT];
  static char reply[MAX_RESPONSE];
  static const char btw_prompt[] =
      "You are answering one side question asked beside a coding agent's "
      "session; no conversation history is attached. Answer briefly, in "
      "plain text, from the question alone.";
  Buffer buffer = { body, sizeof (body), 0 };
  const cJSON *message;
  const cJSON *content;
  cJSON *parsed;
  cJSON *choices;
  const char *response = NULL;
  size_t answer_length;
  int status;

  trim_spaces (question);
  if (question[0] == 0)
    {
      print_formatted ("usage: /btw <question> asks the model one side question\n");
      return -1;
    }
  if (buffer_append_string (&buffer, "{\"model\":") < 0
      || append_json_text (&buffer, msg_model_name ()) < 0
      || buffer_append_string (&buffer, ",\"messages\":[{\"role\":\"system\",\"content\":") < 0
      || append_json_text (&buffer, btw_prompt) < 0
      || buffer_append_string (&buffer, "},{\"role\":\"user\",\"content\":") < 0
      || append_json_text (&buffer, question) < 0
      || buffer_append_string (&buffer, "}]}") < 0)
    {
      print_formatted ("error: the side question is too long\n");
      return -1;
    }
  /* The wait can outlive a quiet API timeout, so say what is running
     before it starts, exactly as the fold does. */
  print_line_break ();
  print_formatted ("[btw] asking the model a side question...\n");
  status = transport_post_endpoint_threaded (body, buffer.length, &response, reply);
  if (esc_interrupted)
    {
      /* An ESC spent in the wait cancels the side question and keeps
         the session alive; a SIGINT keeps its flags so the run still
         ends, as in the fold. */
      esc_interrupted = 0;
      interrupted = 0;
      if (status < 0)
        {
          print_formatted ("[btw] cancelled\n");
          return EXIT_CANCELLED;
        }
    }
  if (status < 0)
    {
      print_formatted ("error: the side question request failed\n");
      return -1;
    }
  parsed = cJSON_Parse (response);
  if (parsed == NULL)
    {
      print_formatted ("error: the side question response was not valid JSON\n");
      return -1;
    }
  msg_record_usage (parsed);
  choices = cJSON_GetObjectItemCaseSensitive (parsed, "choices");
  message = cJSON_GetObjectItemCaseSensitive (cJSON_GetArrayItem (choices, 0), "message");
  content = cJSON_GetObjectItemCaseSensitive (message, "content");
  if (!cJSON_IsString (content) || content->valuestring[0] == 0)
    {
      cJSON_Delete (parsed);
      print_formatted ("error: the side question response carried no answer\n");
      return -1;
    }
  answer_length = strlen (content->valuestring);
  print_formatted ("[btw] ");
  write_sanitized (content->valuestring, answer_length);
  if (content->valuestring[answer_length - 1] != '\n')
    print_formatted ("\n");
  cJSON_Delete (parsed);
  return 0;
}

/* A /btw line typed while the agent works is a command, not a
   direction for the model. Live steering is the natural home for a
   side question - the model is busy, the human wants an answer beside
   the run - but the queue's consumers wrap every line they drain in
   HUMAN STEERING text, which would hand the slash command to the model
   to interpret instead of running it. This filter runs at those drain
   breaks, where no request can be in flight, and each line beginning
   /btw runs the side question right there. The boundary matches the
   [You] prompt exactly - the text after the first space is the
   question, any other shape prints the usage hint - so one rule holds
   wherever a line can be typed: the prompt, live steering, and the
   [steer]: prompts whose text rides the same blob. The handler owns
   its own failure and cancel lines, so a failed or cancelled side
   question never fails the steering around it. A pending interrupt
   claims the break: the flags an ESC or SIGINT left behind while the
   command or request ran mean the run is unwinding, not continuing,
   so the /btw lines stay steering text - executing one would post a
   request already doomed, and its ESC-cancel branch would clear the
   flags the unwind still needs. */
static void
run_steered_btw_commands (char *steering)
{
  char *read = steering;
  char *write = steering;

  while (*read != 0)
    {
      char *end = read;
      size_t length;
      int wrapped;

      while (*end != 0 && *end != '\n')
        end++;
      wrapped = *end == '\n';
      length = (size_t)(end - read);
      /* Terminate the line in place: the handler trims and JSON-escapes
         the question from this very buffer, and the /btw line never
         rejoins the steering text either way. */
      read[length] = 0;
      if (length >= 4 && strncmp (read, "/btw", 4) == 0 && !interrupted)
        {
          if (length == 4 || read[4] != ' ')
            print_formatted ("usage: /btw <question> asks the model one side question\n");
          else
            handle_btw_command (read + 5);
        }
      else
        {
          memmove (write, read, length);
          write += length;
          if (wrapped)
            *write++ = '\n';
        }
      read = end + (wrapped ? 1 : 0);
    }
  *write = 0;
}

/* Drain queued live steering into `steer` with its /btw lines executed.
   The filter runs first - `steer` may already hold steering composed at
   an approval or post-execution prompt, whose lines deserve the same
   command treatment - then the ring drains in, and the loop repeats
   while the side questions keep queueing fresh steering: each one is
   itself a request whose live-input window accepts lines. Returns -1
   only when the joined steering outgrows the buffer, the failure
   steering_append has always reported. */
static int
drain_steering_lines (char *steer, size_t capacity)
{
  for (;;)
    {
      run_steered_btw_commands (steer);
      if (!steering_available ())
        return 0;
      if (steering_append (steer, capacity) < 0)
        return -1;
    }
}

static int
add_pending_request_steering (void)
{
  char steering[MAX_COMMAND];

  steering[0] = 0;
  if (drain_steering_lines (steering, sizeof (steering)) < 0)
    return -1;
  if (steering[0] == 0)
    return 0;
  {
    char user_message[MAX_COMMAND + 64];

    snprintf (user_message, sizeof (user_message), "HUMAN STEERING DURING AI REQUEST: %s", steering);
    return msg_add_text ("user", user_message, 0);
  }
}

/* The round-budget auto-steering ladder, in the harness's voice like
   the steering notices. Reasoning models re-think from scratch every
   round (prior reasoning is never stored), so a complex task can drift
   into endless information collection until the round limit cuts the
   model off mid-stride with no answer at all. The ladder is advisory
   only: a turn with zero landed patches hears three escalating nudges
   — gentle at an eighth of the budget, firm at a quarter, final blame
   at three eighths — and each mark is that tier's ceiling, not a
   fixed appointment: once a tier has fired, four more zero-edit
   rounds bring the next tier early instead of waiting out its
   fraction, so the cadence tightens to match the stall it watches.
   Each nudge rides one request as a pinned block, every tool staying
   live throughout, so a legitimate multi-file audit or
   refactor runs uninterrupted and the static tools array keeps the
   provider's prefix prompt cache warm. The first landed patch
   silences every remaining checkpoint, and each nudge leaves the
   read-only escape open so an investigative task is never pressured
   into fabricating edits. When the budget itself is reached the turn
   enters the wrap-up grace: a pinned countdown on every remaining
   request, tools still live, and only the grace's last request omits
   the tools array so the model is guaranteed to return its final
   answer in text. AI_WRAPUP_ROUNDS = 0 collapses the grace to that
   single toolless final request. */

/* The plan citation the nudges append when a task_state plan is
   active: the open-task count and, when one is actionable, its
   title, so a nudge points at the plan's own pending work instead
   of a generic exhortation. Empty when no plan is active or every
   task is settled - the static wording stands on its own. The
   citation is capped tight so the steer notice's buffer always
   holds the whole message even with a long title. */
static const char *
steer_plan_citation (void)
{
  static char citation[160];
  const char *title = tasks_next_title ();
  int open_tasks = tasks_open_count ();

  if (open_tasks == 0)
    return "";
  if (title == NULL)
    snprintf (citation, sizeof (citation),
              " The task_state plan still lists %d open task%s, all blocked.",
              open_tasks, open_tasks == 1 ? "" : "s");
  else
    snprintf (citation, sizeof (citation),
              " The task_state plan still lists %d open task%s; next: \"%.60s\".",
              open_tasks, open_tasks == 1 ? "" : "s", title);
  return citation;
}

/* One advisory tier of the zero-edit ladder: sets the one-shot latch
   that msg_append_context renders on exactly the next request, and
   logs the checkpoint. The wording always allows answering directly
   when the task needs no changes, and cites the task_state plan's
   open tasks when a plan is active. */
static void
add_steer_nudge (int tier, int round)
{
  char message[MAX_LINE];

  wrapup_notices++;
  if (tier == 1)
    {
      snprintf (message, sizeof (message),
                "SYSTEM NOTICE: %d tool rounds used with no edits yet; apply your first edit "
                "once ready, or answer directly if the request is read-only.%s",
                round, steer_plan_citation ());
      print_formatted ("[auto-steer: gentle nudge sent after %d rounds]\n", round);
    }
  else if (tier == 2)
    {
      snprintf (message, sizeof (message),
                "SYSTEM NOTICE: %d tool rounds used with no edits yet; stop redundant "
                "searches and begin writing the changes, or state the blockers (or answer "
                "directly if the request is read-only).%s",
                round, steer_plan_citation ());
      print_formatted ("[auto-steer: firm nudge sent after %d rounds]\n", round);
    }
  else
    {
      /* The final blame splits by mode: an interactive run may stop and
         check in with its human about how to proceed, while a one-shot
         has no one to ask — stalling there just burns the remaining
         budget, so it must land the patch or report. */
      if (one_shot)
        snprintf (message, sizeof (message),
                  "SYSTEM NOTICE: %d tool rounds elapsed with zero edits landed. This is a "
                  "non-interactive run — do not stop to ask for confirmation; either apply "
                  "your concrete patch now or, if truly blocked or read-only, emit your "
                  "final report. No further edit warnings until the round budget.%s",
                  round, steer_plan_citation ());
      else
        snprintf (message, sizeof (message),
                  "SYSTEM NOTICE: %d tool rounds elapsed with zero edits landed. Either apply "
                  "a concrete patch immediately, or use ask_user (or stop) to check in with "
                  "the user on how to proceed (or answer directly if the request is read-only). "
                  "No further edit warnings until the round budget.%s",
                  round, steer_plan_citation ());
      print_formatted ("[auto-steer: final zero-edit warning sent after %d rounds]\n", round);
    }
  msg_note_steer (message);
}

/* The wrap-up grace's entry: the budget is spent, so the countdown pin
   takes over from the nudges for every remaining request. Only the
   log speaks here — the model hears the pin itself. */
static void
enter_wrapup_grace (int requests_left)
{
  wrapup_notices++;
  print_formatted ("[wrap-up grace entered: %d request%s left]\n", requests_left,
                   requests_left == 1 ? "" : "s");
}

static int
process_response (const char *body)
{
  cJSON *response;
  cJSON *error;
  cJSON *choices;
  cJSON *choice;
  cJSON *message;
  cJSON *content_item;
  cJSON *tool_calls;
  char content[MAX_LINE];
  ToolCall calls[MAX_TOOL_CALLS];
  size_t call_count = 0;

  response = cJSON_Parse (body);
  if (response == NULL)
    {
      print_formatted ("error: AI response is malformed\n");
      return -1;
    }

  error = cJSON_GetObjectItemCaseSensitive (response, "error");
  if (error != NULL)
    {
      cJSON *message_value = cJSON_GetObjectItemCaseSensitive (error, "message");

      if (copy_json_string (message_value, content, sizeof (content)) < 0)
        print_formatted ("error: AI endpoint returned an error response\n");
      else
        {
          char safe[MAX_LINE];

          sanitize_data_text (safe, sizeof (safe), content, strlen (content));
          print_formatted ("error: AI endpoint: %s\n", safe);
        }
      cJSON_Delete (response);
      return -1;
    }

  choices = cJSON_GetObjectItemCaseSensitive (response, "choices");
  if (!cJSON_IsArray (choices) || cJSON_GetArraySize (choices) < 1)
    {
      print_formatted ("error: AI response has no choice\n");
      cJSON_Delete (response);
      return -1;
    }

  choice = cJSON_GetArrayItem (choices, 0);
  message = cJSON_GetObjectItemCaseSensitive (choice, "message");
  if (!cJSON_IsObject (message))
    {
      print_formatted ("error: AI response has no message\n");
      cJSON_Delete (response);
      return -1;
    }
  msg_record_usage (response);

  content[0] = 0;
  content_item = cJSON_GetObjectItemCaseSensitive (message, "content");
  if (content_item != NULL && !cJSON_IsNull (content_item)
      && copy_json_string (content_item, content, sizeof (content)) < 0)
    {
      print_formatted ("error: assistant content is too long or malformed\n");
      cJSON_Delete (response);
      return -1;
    }

  tool_calls = cJSON_GetObjectItemCaseSensitive (message, "tool_calls");
  if (tool_calls != NULL && !cJSON_IsNull (tool_calls) && !cJSON_IsArray (tool_calls))
    {
      print_formatted ("error: AI response is malformed\n");
      cJSON_Delete (response);
      return -1;
    }
  if (cJSON_IsArray (tool_calls))
    {
      cJSON *item;

      cJSON_ArrayForEach (item, tool_calls)
      {
        if (call_count == MAX_TOOL_CALLS)
          {
            print_formatted ("error: too many tool calls in one response\n");
            cJSON_Delete (response);
            return -1;
          }
        if (toolcall_parse (item, &calls[call_count]) < 0)
          {
            strcpy (calls[call_count].id, "tool-0");
            strcpy (calls[call_count].name, "run_terminal_command");
            calls[call_count].command[0] = 0;
            calls[call_count].supported = 1;
            calls[call_count].valid = 0;
          }
        call_count++;
      }
    }

  if (add_assistant_response (content, calls, call_count) < 0)
    {
      print_formatted ("error: assistant response exceeds conversation limit\n");
      cJSON_Delete (response);
      return -1;
    }
  cJSON_Delete (response);
  /* A text-only response ends a one-shot's turn: the landing line
     answers "did it land?" right before the exit summary. */
  if (one_shot && call_count == 0)
    run_landing_report ();
  if (one_shot)
    msg_print_usage_summary ();
  if (call_count == 0)
    {
      if (!transport_stream_printed_content ())
        {
          print_formatted ("\n[AI Response]:\n");
          if (content[0] != 0)
            print_data_line (content, strlen (content));
          else if (one_shot)
            {
              /* Exit-0-with-nothing is the worst ending a supervisor
                 can read: without the transcript tail it is
                 indistinguishable from success. A one-shot that ends
                 with no text, no tool calls, and nothing streamed is
                 context exhaustion surfacing, so the run names the fold
                 count and exits distinctly — the status is the decision
                 point (take over, or resume narrower), while interactive
                 keeps (empty response) because a human is watching. */
              print_formatted ("error: empty final response, compacted ×%d: the context is likely exhausted; "
                               "the session survives, so resume with --continue and a narrower task, or take over.\n",
                               msg_compaction_count ());
              if (agent_exit_status == EXIT_SUCCESS)
                agent_exit_status = EXIT_EMPTY_RESPONSE;
              return -agent_exit_status;
            }
          else
            print_formatted ("(empty response)\n");
        }
      return 0;
    }
  if (dispatch_tool_calls (calls, call_count, workspace_root, current_directory) < 0)
    return -1;
  if (one_shot && agent_exit_status != EXIT_SUCCESS)
    return -agent_exit_status;
  return 1;
}

/* The shell-mode `!` runner records its conversation messages through
   this sink; run.c never touches the message store directly. */
static int
shell_message_sink (const char *message)
{
  return msg_add_text ("user", message, 0);
}

/* The tool-call module records finished tool-role messages through this
   sink; toolcall.c never touches the message store directly. */
static int
tool_message_sink (const char *json, size_t length)
{
  return msg_add (json, length, ROLE_TOOL);
}

/* The -f flag records its attachments through this collector; the array
   stays here because the /file and @ commands append to the same queue
   at runtime and the queue drains after each prompt. */
static int
collect_attachment (const char *path)
{
  if (attachment_count == MAX_ATTACHMENTS)
    return -1;
  attachment_paths[attachment_count++] = path;
  return 0;
}

/* tty state and --ui pick plain output versus styled, and the charset heal
   runs before the first output byte. */
static void
setup_terminal (void)
{
  const char *term = getenv ("TERM");

  terminal_styling_set (!ui_mode && isatty (STDOUT_FILENO) && getenv ("NO_COLOR") == NULL && term != NULL && term[0] != 0
                        && strcmp (term, "dumb") != 0);
  /* --quiet starts the session folded; /quiet toggles it at runtime.
     Hiding command output means the same thing in both layouts: the
     pane feed keeps streaming, it just carries fold markers instead of
     the output bytes. */
  print_set_quiet (cli_quiet ());
  /* --no-ask arms the same way: parsed before setup_terminal runs, it
     decides the starting state of the question channel for every mode
     (interactive, one-shot, TUI backend, subagent), and /ask owns the
     transitions after that. */
  ask_user_enabled = !cli_no_ask ();
  dispatch_set_ask_enabled (ask_user_enabled);
  request_set_ask_enabled (ask_user_enabled);
  /* A previously run program can leave the terminal with the DEC graphics
     charset selected, and this run's own output would render as line
     drawing. Restore the default state before the first byte: G0 back to
     ASCII (ESC ( B) and selected (SI). Healthy terminals ignore this;
     a garbled one recovers. */
  if (!ui_mode && isatty (STDOUT_FILENO))
    write_all (STDOUT_FILENO, "\033(B\017", 4);
}

/* -C/--cwd: resolve the workspace, enter it, and tell the execution
   module the scope every later check uses. */
static int
enter_workspace (void)
{
  if (cli_workspace_directory () != NULL && realpath (cli_workspace_directory (), workspace_root) == NULL)
    {
      fprintf (stderr, "error: cannot resolve workspace directory: %s\n", strerror (errno));
      return -1;
    }
  /* The extra roots register after the -C realpath settles but before
     the chdir, so a relative --add-dir resolves against the launch
     directory exactly the way -C does. Unresolvable grants are startup
     errors, not silent drops. */
  if (roots_register (cli_workspace_directory () != NULL) < 0)
    return -1;
  if (cli_workspace_directory () != NULL && chdir (workspace_root) < 0)
    {
      fprintf (stderr, "error: cannot enter %s: %s\n", cli_workspace_directory (), strerror (errno));
      return -1;
    }
  run_set_workspace (cli_workspace_directory (), workspace_root);
  if (getcwd (current_directory, sizeof (current_directory)) == NULL)
    snprintf (current_directory, sizeof (current_directory), ".");
  return 0;
}

/* -e builds its prompt before any interactive input could add to it; the
   -f attachments parsed at startup join it here. */
static int
build_one_shot_prompt (char *prompt, size_t capacity)
{
  Buffer initial_prompt = { prompt, capacity, 0 };

  if (prompt_build_one_shot (cli_exec_prompt (), &initial_prompt, attachment_paths, attachment_count,
                            one_shot)
      < 0)
    return -1;
  return 0;
}

/* Signal handling, the atexit job stop, and the cross-module callback
   registrations: all set once, before the first request. */
static void
setup_runtime (void)
{
  struct sigaction action;

  hide_control_characters ();
  /* Registered after hide_control_characters, so atexit's LIFO order stops
     jobs before the terminal state is restored. */
  atexit (jobs_shutdown);
  memset (&action, 0, sizeof (action));
  action.sa_handler = on_signal;
  sigemptyset (&action.sa_mask);
  sigaddset (&action.sa_mask, SIGINT);
  sigaction (SIGINT, &action, NULL);
  sigaction (SIGTERM, &action, NULL);
  signal (SIGPIPE, SIG_IGN);
  /* The transport builds each request (and each retry) through ai.c's
     build_request and drives the terminal's live input while the request
     runs; both are registered once, here, before the first request. */
  transport_set_request_builder (build_request);
  run_set_message_sink (shell_message_sink);
  toolcall_set_tool_message_sink (tool_message_sink);
  /* The request module owns build_request and the context pins: it
     gets the run configuration once, here, after the environment and
     workspace have settled. */
  request_configure (model, thinking_effort, streaming_enabled,
                     subagent_depth, ask_user_enabled,
                     workspace_root, current_directory);
  /* The dispatch module runs the tool handlers on ai.c's behalf: it
     gets the run configuration once, here, after the environment and
     flags have settled, and drains its post-execution steering through
     ai.c's line-aware consumer so /btw lines run there too. */
  dispatch_configure (command_timeout, landlock_enabled, subagent_depth);
  dispatch_set_steering_drain (drain_steering_lines);
  transport_set_live_input (steering_begin_live_input, live_steering_prompt, steering_poll_live_input,
                            steering_end_live_input, steering_show_heartbeat, steering_erase_heartbeat,
                            ui_mode || !one_shot);
  skill_load_skills ();
  conversation_reset ();
}

/* The interactive banner: identity, endpoint, sandbox, and steering
   lines, all suppressed for -e. */
static void
print_startup_banner (void)
{
  print_formatted ("ai %s %s %s interactive AI agent\n", VERSION, BUILD_DATE, BUILD_REVISION);
  print_formatted ("Endpoint: http://%s:%d%s\n", transport_api_host (), transport_api_port (),
                   transport_api_path ());
  {
    char timeout_text[16];

    snprintf (timeout_text, sizeof (timeout_text), "%ds", command_timeout);
    /* "auto" labels the unset knob: the model's own adaptive default,
       which probes show swings widely (9 to 171 reasoning tokens on the
       same trivial prompt), unlike the pinned low/high/max values. */
    print_formatted ("Model: %s; thinking: %s; API timeout: %ds; command timeout: %s; tool rounds: %d\n",
                     model, thinking_effort[0] != 0 ? thinking_effort : "auto",
                     transport_api_timeout (),
                     command_timeout > 0 ? timeout_text : "none", max_tool_rounds);
  }
  print_formatted ("Workspace: %s (%s)\n", cli_workspace_directory () != NULL ? workspace_root : current_directory,
                   cli_workspace_directory () != NULL ? "scoped" : "unrestricted");
  {
    char extras[1024];

    roots_render (extras, sizeof (extras));
    /* Only when an operator grant widened the built-in pair: the TUI
       thoughts pane shows just this banner's tail, so an unconditional
       row would scroll the model/timeout line out of view for every
       run. The --quiet line below follows the same rule, and the
       built-ins stay documented in doc/workspace.md. */
    if (extras[0] != 0 && roots_operator_granted ())
      print_formatted ("Extra directories: %s\n", extras);
  }
  if (cli_workspace_directory () != NULL && !full_access)
    {
      if (!landlock_enabled)
        print_formatted ("Sandbox: lexical path filter (landlock disabled)\n");
      else if (landlock_supported () > 0)
        print_formatted ("Sandbox: landlock rules + lexical path filter\n");
      else
        print_formatted ("Sandbox: lexical path filter (landlock unavailable on this kernel)\n");
    }
  /* Only when the switch moved the searches off the built-in tools,
     mirroring the extras and --quiet rows: the default banner keeps
     its height, and the row's absence is itself the answer — the
     built-in grep and find tools answer. The external pair takes the
     directory sweeps with the built-in walker as fallback, the same
     deal the subcommand helps state. */
  if (search_engine_external ())
    print_formatted ("Search: host rg and fd (external)\n");
  print_formatted ("Session: %s\n", session_target ()[0] != 0 ? session_target () : "ephemeral (-S <name> saves it)");
  print_formatted (steering_multiline_keys_active ()
                      ? "Multiline: C-J newline, Enter submit. /help shows commands.\n"
                      : "Multiline input ends with an empty line. /help shows commands.\n");
  print_formatted ("Live steering: type lines while AI requests or commands run.\n");
  /* One line, and no taller: the TUI thoughts pane shows only the tail
     of this banner, so an extra line here scrolls the model/timeout
     line out of view. */
  if (cli_no_shell ())
    print_formatted ("Shell tools disabled by --no-shell: file tools and task_state only; @ <path> still attaches.\n");
  else
    print_formatted ("Shell mode: ! <command> runs it here; @ <path> attaches a file to the next prompt.\n");
  if (full_access)
    print_formatted ("Full access: commands run immediately; steering is offered after each one.\n");
  else
    print_formatted ("Every command is shown for allow/edit/steer/trust/force/refuse before execution.\n");
  /* Only when --quiet asked for it, so the default banner keeps its
     height; in the TUI this one line is the visible proof the flag
     reached the backend. */
  if (print_quiet ())
    print_formatted ("Command and tool output fold on screen (--quiet); /quiet shows it in full.\n");
}

/* A one-shot run has no banner, and nothing else prints until the model
   answers, so the terminal can sit silent for the whole API timeout. This
   one line up front names the build, the model, and the endpoint, giving
   the wait a visible cause and catching a wrong AI_MODEL or AI_API_URL at
   once instead of after the reply. Skipped under --ui, whose reader wants
   tagged protocol lines, not prose. */
static void
print_one_shot_info (void)
{
  /* The guarded history flag rides this line when set: it is the one
     visible proof a supervised run passed --no-vcs. A --btw run shares
     the line with the mode named, so the wait reads as the side
     question it is. */
  const char *mode = cli_btw_question () != NULL ? "side question" : "one-shot";

  print_formatted (cli_no_vcs ()
                      ? "ai %s %s %s %s; Model: %s; Endpoint: http://%s:%d%s; git history guarded (--no-vcs)\n"
                      : "ai %s %s %s %s; Model: %s; Endpoint: http://%s:%d%s\n",
                   VERSION, BUILD_DATE, BUILD_REVISION, mode, model, transport_api_host (),
                   transport_api_port (), transport_api_path ());
}

/* Transcript persistence is opt-in: -S <name> targets its file in the
   workspace's store under ~/.ai/projects, --resume keeps appending to
   its file, and --continue picks the newest saved .jsonl in the store
   (the -S one when a name is given). With none of them the run is
   ephemeral and nothing is written anywhere. The -S target was bound
   after the workspace was entered; --resume and --continue set theirs
   below. */
static int
open_session (void)
{
  if (cli_session_resume_path () != NULL)
    {
      session_target_set (cli_session_resume_path ());
      if (msg_resume (session_target ()) < 0)
        {
          fprintf (stderr, "error: cannot read session %s: %s\n", cli_session_resume_path (), strerror (errno));
          return -1;
        }
    }
  else if (cli_session_continue ())
    {
      if (!session_named () && find_newest_session () < 0)
        return -1;
      if (session_target ()[0] == 0 || msg_resume (session_target ()) < 0)
        {
          /* A named session is an explicit opt-in, so a missing one still
             starts recording at its store target; unnamed --continue with
             nothing to find stays ephemeral. */
          if (!session_named ())
            session_target_clear ();
          print_formatted ("[session] no previous session in %s; starting fresh\n",
                           session_named () ? session_target () : session_store ());
        }
    }
  return 0;
}

/* Flips the display-only fold for command and tool output; the note at
   the call site in ai_main covers what the fold does and does not
   touch. */
static void
handle_quiet_command (void)
{
  print_set_quiet (!print_quiet ());
  print_formatted (print_quiet () ? "[quiet mode is now ON; command and tool output fold on screen]\n"
                                  : "[quiet mode is now OFF; command and tool output stream in full]\n");
}

/* The live half of --no-ask: the request builder consults the
   gate at schema assembly, so the next round carries (or drops)
   the tool and the model only ever plans around a channel that
   answers. --no-ask stays the hard off switch for the run —
   the answer read blocks with no timeout, so a start that asked
   for no questions cannot re-arm itself from the prompt — while
   /ask owns every other transition, re-enabling being the
   useful direction: the default is on. Returns the new ask state
   for the caller's flag. */
static int
handle_ask_command (int ask_user_enabled)
{
  if (cli_no_ask ())
    print_formatted ("[ask mode is locked OFF by --no-ask for this run]\n");
  else
    {
      ask_user_enabled = !ask_user_enabled;
      dispatch_set_ask_enabled (ask_user_enabled);
      request_set_ask_enabled (ask_user_enabled);
      print_formatted (ask_user_enabled
                         ? "[ask mode is now ON; the model may ask you questions]\n"
                         : "[ask mode is now OFF; the model no longer has the ask_user tool]\n");
    }
  return ask_user_enabled;
}

/* The tty startup heal, on demand: a program run after this one
   can leave the DEC graphics charset selected, and every later
   line renders as line drawing. G0 back to ASCII and selected
   restores the terminal without restarting the session. Without
   a terminal on stdout — the TUI pipe, a redirect — there is
   nothing to heal, and control bytes never go into a pipe. */
static void
handle_refresh_command (int ui_mode)
{
  if (!ui_mode && isatty (STDOUT_FILENO))
    {
      write_all (STDOUT_FILENO, "\033(B\017", 4);
      print_formatted ("[terminal state restored]\n");
    }
  else
    print_formatted ("[refresh] nothing to restore: stdout is not a terminal\n");
}

/* /untrust's body: a word drops one remembered prefix so its
   commands prompt for approval again, no word clears the list, and
   an unknown word is reported rather than ignored. */
static void
handle_untrust_command (const char *untrust_cursor)
{
  char untrust_word[MAX_PATH];
  size_t untrust_length;

  while (*untrust_cursor == ' ' || *untrust_cursor == '\t')
    untrust_cursor++;
  untrust_length = strlen (untrust_cursor);
  if (untrust_length >= sizeof (untrust_word))
    {
      print_formatted ("[trust] word is too long\n");
      return;
    }
  memcpy (untrust_word, untrust_cursor, untrust_length + 1);
  while (untrust_length > 0
         && (untrust_word[untrust_length - 1] == ' '
             || untrust_word[untrust_length - 1] == '\t'))
    untrust_word[--untrust_length] = 0;
  if (untrust_word[0] == 0)
    {
      if (trusted_prefix_count () == 0)
        print_formatted ("[trust] nothing is trusted this session\n");
      else
        {
          trusted_prefix_clear ();
          print_formatted ("[trust] list cleared; commands prompt for approval again\n");
        }
    }
  else if (trusted_prefix_find (untrust_word) < 0)
    print_formatted ("[trust] %s is not in the trust list\n", untrust_word);
  else
    {
      trusted_prefix_remove (untrust_word);
      print_formatted ("[trust] %s removed; matching commands prompt again\n", untrust_word);
    }
}

/* run_conversation_turn's outcome. TURN_DONE: the turn finished and
   the caller runs its normal loop tail. TURN_NEXT: the turn aborted
   without a fatal error and the caller reads the next prompt. Any
   other value is a positive exit status the caller returns as
   ai_main's own. */
#define TURN_NEXT (-1)
#define TURN_DONE 0

/* One turn of the conversation: the requests that carry the prompt
   the loop just recorded, the tool rounds that answer it, and the
   pending-request steering that follows. */
static int
run_conversation_turn (void)
{
  static char response_storage[MAX_RESPONSE];
  const char *response_start = NULL;
  int result;
  int round;
  int pending_round = 0;
  /* The auto-steering ladder's per-turn state: each advisory nudge
     fires at most once (a failed request that retries (round--) must
     not send a second copy), and grace_entered marks the turn past
     its budget, where the countdown pin replaces the nudges. The
     scheduled marks are each tier's latest round — the ladder also
     escalates on behavior, so an ignored nudge fires the next tier
     before its mark. */
  int nudge1_sent = 0;
  int nudge2_sent = 0;
  int nudge3_sent = 0;
  int grace_entered = 0;
  int nudge1_round = max_tool_rounds / 8;
  int nudge2_round = max_tool_rounds / 4;
  int nudge3_round = max_tool_rounds * 3 / 8;
  /* The behavioral fuse: the round the last nudge fired at, and the
     zero-edit rounds past it that fire the next tier early. Several
     rounds without a reaction is evidence the nudge was read and
     ignored, not missed. */
  int nudge_last_round = 0;
  int nudge_gap = 4;
  /* The grace period's length: the configured requests, clamped to a
     quarter of the budget so a small budget's runway stays
     proportional, and never fewer than one request — the toolless
     final reply always exists. AI_WRAPUP_ROUNDS = 0 asks for no
     runway, which still means that single final request. */
  int grace_total = wrapup_rounds > 0
                        ? (wrapup_rounds < max_tool_rounds / 4 ? wrapup_rounds : max_tool_rounds / 4)
                        : 0;

  if (grace_total == 0)
    grace_total = 1;

  reap_jobs ();
  /* The working indicators name the round in flight: this turn's
     first request is round 1, and the limits ride along so every
     later round of the turn publishes them too. The wrapup pair names
     the grace length in requests past the budget. */
  round_current = 1;
  round_limit = max_tool_rounds;
  wrapup_limit = grace_total;
  wrapup_current = 0;
  wrapup_notices = 0;
  /* The wrapup pin and the toolless-final flag are per-turn — nothing
     from the last turn's grace leaks into this one's requests — while
     the patch count the indicators print stays conversation-scoped:
     edits landed in an earlier turn keep counting, so a landed file
     never reads as zero and the zero-edit ladder stays silent for the
     rest of the conversation once any edit lands. */
  msg_note_wrapup (0);
  request_set_final_reply (0);
  if (transport_call_endpoint_threaded (&response_start, response_storage) < 0)
    {
      size_t old_count;
      int shed_prompt = 0;

      if (esc_interrupted)
        {
          /* ESC aborted this turn only: the conversation, the
             context, and the session all stay, so the flags clear
             before the loop's idle-exit check can act on them. A
             one-shot has no next turn, so it ends the run
             cancelled. */
          esc_interrupted = 0;
          interrupted = 0;
          if (one_shot)
            agent_exit_status = EXIT_CANCELLED;
          else
            return TURN_NEXT;
        }
      old_count = msg_count ();
      msg_drop_oldest ();
      if (old_count == msg_count () && msg_count () > 0
          && msg_at (msg_count () - 1)->role == ROLE_USER)
        {
          /* Nothing older can go; forget this unsent prompt so the
             conversation stays sendable for the next turn. */
          msg_shed_last_user ();
          shed_prompt = 1;
        }
      if ((old_count == msg_count () && !shed_prompt) || one_shot)
        {
          if (agent_exit_status == EXIT_SUCCESS)
            return 1;
          return one_shot ? agent_exit_status : 1;
        }
      return TURN_NEXT;
    }
  result = process_response (response_start);
  if (result < 0)
    {
      if (agent_exit_status == EXIT_SUCCESS)
        return 1;
      return one_shot ? agent_exit_status : 1;
    }
  pending_round = result;
  for (round = 1; result == 1; round++)
    {
      /* The grace entry: the budget is spent while the model still
         wants tools, so the turn runs its final runway. Entry comes
         first in the body so the iteration that reaches the edge
         enters and then stops on the grace's last round — never
         before the pin has ridden every request it names. */
      if (!grace_entered && round >= max_tool_rounds)
        {
          grace_entered = 1;
          round_limit = max_tool_rounds + grace_total;
          enter_wrapup_grace (grace_total);
        }
      /* The hard stop: budget plus grace. A response that still wants
         tools here ignored the countdown pin; the turn is over either
         way, and the stop notice is the exit summary a one-shot run
         reports against. */
      if (grace_entered && round >= round_limit)
        {
          print_formatted ("\n[AI Response]: Stopped after %d tool rounds (round budget %d, "
                           "wrap-up %d); raise AI_TOOL_ROUNDS for longer tasks.\n",
                           round, max_tool_rounds, grace_total);
          if (one_shot)
            run_landing_report ();
          result = 0;
          break;
        }
      /* The advisory ladder: gentle at an eighth, firm at a quarter,
         final blame at three eighths — the marks are each tier's
         latest round, not a fixed wait. The ladder also escalates on
         behavior: once a tier has fired, four more tool rounds with
         still no patch landed fire the next tier early, so a turn
         that keeps reading after the gentle nudge meets the firm one
         well before its quarter. Each tier fires at most once, only
         while no patch has landed and only before the grace. A landed
         patch silences every remaining checkpoint — the ladder exists
         for the zero-edit drift, not for real work. Budgets of eight
         rounds or less skip the nudges entirely so they cannot crowd
         the budget edge. */
      if (!grace_entered && max_tool_rounds > 8 && dispatch_patches_applied () == 0)
        {
          if (!nudge1_sent && round == nudge1_round)
            {
              nudge1_sent = 1;
              nudge_last_round = round;
              add_steer_nudge (1, round);
            }
          else if (!nudge2_sent
                   && (round == nudge2_round
                       || (nudge1_sent && round >= nudge_last_round + nudge_gap)))
            {
              nudge2_sent = 1;
              nudge_last_round = round;
              add_steer_nudge (2, round);
            }
          else if (!nudge3_sent
                   && (round == nudge3_round
                       || (nudge2_sent && round >= nudge_last_round + nudge_gap)))
            {
              nudge3_sent = 1;
              nudge_last_round = round;
              add_steer_nudge (3, round);
            }
        }
      response_start = NULL;
      reap_jobs ();
      /* Loop round k issues request k+1: the indicators count the
         request in flight, 1-based, so the limit's last request reads
         round_limit/round_limit and the round a retry resends
         (round-- above) republishes the same number. Past the budget,
         the wrap-up pair and the countdown pin follow the round, and
         the grace's last request is marked toolless so its reply must
         be the final text. */
      round_current = round + 1;
      if (grace_entered)
        {
          wrapup_current = round_current - max_tool_rounds;
          msg_note_wrapup (round_limit - round);
          request_set_final_reply (round_current == round_limit);
        }
      if (transport_call_endpoint_threaded (&response_start, response_storage) < 0)
        {
          size_t old_count;

          if (esc_interrupted)
            {
              /* Same contract as the first-request site: the turn
                 stops, the session stays, and the flags clear so
                 the next prompt runs. */
              esc_interrupted = 0;
              interrupted = 0;
              if (one_shot)
                agent_exit_status = EXIT_CANCELLED;
              else
                {
                  result = 0;
                  break;
                }
            }
          old_count = msg_count ();
          msg_drop_oldest ();
          if (old_count == msg_count () || one_shot)
            {
              if (agent_exit_status == EXIT_SUCCESS)
                return 1;
              return one_shot ? agent_exit_status : 1;
            }
          round--;
          continue;
        }
      result = process_response (response_start);
      if (result < 0)
        {
          if (agent_exit_status == EXIT_SUCCESS)
            return 1;
          return one_shot ? agent_exit_status : 1;
        }
    }
  if (pending_round == 0 && add_pending_request_steering () < 0)
    return 1;
  return TURN_DONE;
}

/* Startup's outcome, in run_conversation_turn's shape: START_NEXT
   means the next stage may run, and any other value — including zero,
   which a successful --list or --prune verb produces — is the exit
   status ai_main returns. */
#define START_NEXT (-1)

/* Startup through the session store: arguments, terminal and editor
   plumbing, the environment, the workspace, and -S's binding.
   START_NEXT means the conversation may start; anything else is the
   exit status ai_main returns. */
static int
prepare_conversation (int argc, char **argv)
{
  cli_set_attachment_collector (collect_attachment);
  if (cli_parse_arguments (argc, argv) < 0)
    return 2;
  setup_terminal ();
  editor_set_prompt_printer (print_editor_prompt);
  editor_set_interrupt_checker (interrupt_is_pending);
  steering_set_idle_hook (reap_jobs);
  if (configure_environment () < 0)
    return 2;
  session_subagent_set (subagent_depth);
  if (enter_workspace () < 0)
    return 2;
  /* The store is keyed by the workspace entered above; bind -S's target
     now, before the banner or a verb could print or scan a session
     path. A run that names a session but cannot locate the store ends
     here, the same clean startup error the config module gives. */
  if (session_bind () < 0)
    return 2;
  /* --list and --prune are pre-flight verbs: they report on or clean up
     saved transcripts and exit before any conversation, session file, or
     one-shot prompt exists. They run with the workspace entered so the
     store resolves under -C like every other session operation; their
     failures are file errors, not usage errors. */
  if (cli_session_verb () != 0)
    {
      int verb_status;

      if (cli_session_verb () == 1)
        verb_status = session_list ();
      else
        verb_status = session_prune (cli_session_prune_days ());
      return verb_status < 0 ? 1 : 0;
    }
  return START_NEXT;
}

/* The conversation surface: the one-shot prompt, the runtime, the Lisp
   plugins, and the session file with its -l follow-ups. Zero means the
   prompt loop may start; anything else is the exit status ai_main
   returns. */
static int
start_lisp_and_session (char *one_shot_prompt, size_t one_shot_prompt_size)
{
  one_shot = cli_exec_prompt () != NULL;
  if (one_shot && build_one_shot_prompt (one_shot_prompt, one_shot_prompt_size) < 0)
    return 1;
  setup_runtime ();
  /* A --btw run is a one-shot in shape — one request, no [You] prompt —
     so it takes the single info line over the banner without borrowing
     -e's prompt building and loop guards. */
  if (!one_shot && cli_btw_question () == NULL)
    print_startup_banner ();
  else if (!ui_mode)
    print_one_shot_info ();
  /* Lisp plugins register commands and tools and may print warnings.
     One-shot runs are exactly where the model does tool work, so the
     auto-load covers every mode; the load-time tier stays
     safe-hosts-only, which is what bounds what a cloned repository's
     plugins can do at load. */
  lisp_setup (cli_workspace_directory () != NULL ? workspace_root : current_directory,
              interrupt_is_pending);
  lisp_load_plugins ();
  if (open_session () < 0)
    return 2;
  /* -l files are explicit requests, so they evaluate in every mode —
     one-shot included — after the session replay, so ai-send context
     lands after resumed history and ahead of the one-shot prompt. A
     file that cannot be read ends the run; one that fails to evaluate
     only warns. */
  {
    int load_index;

    for (load_index = 0; load_index < cli_load_count (); load_index++)
      if (lisp_load_file (cli_load_path (load_index)) < 0)
        return 1;
  }
  /* The banner tail names the Lisp surface when it is live: printed
     after the loads so the count is real, and only when commands exist
     so the default banner keeps its height (the TUI thoughts pane shows
     only the banner's tail). One-shot runs keep their single info
     line. */
  if (!one_shot && lisp_command_count () > 0)
    print_formatted ("Lisp plugins: %zu command(s) loaded; /plugins lists them.\n",
                     lisp_command_count ());
  return 0;
}

/* The human's verdict on the agent's own channel, with the
   strongest possible human intent behind it: no approval gate,
   the run.c:803 principle for `!` commands. The engine owns the
   mechanics and the honest refusals; this handler owns the two
   audiences — the report for the terminal, and a user message
   for the model, so the next round re-reads the reverted files
   instead of colliding with the stale context it still holds.
   One-shot runs never reach a [You] prompt, so they never see
   this command. */
static void
handle_undo_command (const char *argument)
{
  const char *scope_root = cli_workspace_directory () != NULL ? workspace_root : current_directory;

  if (strcmp (argument, "list") == 0)
    {
      const char *render = tool_undo_list ();

      if (render == NULL)
        print_formatted ("[undo] nothing to revert: no search_replace patch has been applied this "
                         "session.\n");
      else
        print_formatted ("%s", render);
    }
  else
    {
      static char report[MAX_UNDO * (4 * PATH_MAX + 256) + 512];
      static char paths[4 * PATH_MAX + 96];
      char user_message[4 * PATH_MAX + 512];
      long count = 1;
      long reverted;

      if (argument[0] != 0)
        {
          /* 999, not MAX_UNDO: a count past the journal's depth is
             a request for everything, which the engine answers by
             reverting all of it with the bound reported — refusing
             "/undo 12" here would be less honest than complying. */
          count = parse_positive_integer (argument, 999);
          if (count < 0)
            {
              print_formatted ("[undo] usage: /undo [<n>|list]\n");
              return;
            }
        }
      reverted = tool_undo (scope_root, count, report, sizeof (report), paths, sizeof (paths));
      print_formatted ("%s", report);
      if (reverted > 0)
        {
          if (count > reverted)
            snprintf (user_message, sizeof (user_message),
                      "HUMAN UNDID: reverted the last %ld of %ld requested patches (%s); the refused "
                      "entries are still applied. The patch worklog is corrected — re-read these files "
                      "before editing them again.",
                      reverted, count, paths);
          else
            snprintf (user_message, sizeof (user_message),
                      "HUMAN UNDID: reverted the last %ld patch%s (%s). The patch worklog is corrected — "
                      "re-read these files before editing them again.",
                      reverted, reverted == 1 ? "" : "es", paths);
          if (msg_add_text ("user", user_message, 0) < 0)
            print_formatted ("error: cannot record the undo in the conversation\n");
        }
    }
}

static void
handle_skills_command (void)
{
  int index;

  if (skill_count () == 0)
    print_formatted ("No skills found under " SKILLS_DIR " or ~/.ai/skills.\n");
  for (index = 0; index < skill_count (); index++)
    print_formatted ("%s: %s\n", skill_at (index)->name, skill_at (index)->description);
}

static void
handle_plugins_command (void)
{
  size_t plugin_index;

  if (lisp_command_count () == 0 && lisp_tool_count () == 0)
    print_formatted ("No Lisp commands found; plugins load from .agents/lisp and ~/.ai/lisp.\n");
  for (plugin_index = 0; plugin_index < lisp_command_count (); plugin_index++)
    print_formatted ("/%s: %s (%s)\n", lisp_command_at (plugin_index)->name,
                     lisp_command_at (plugin_index)->description,
                     lisp_command_at (plugin_index)->source);
  for (plugin_index = 0; plugin_index < lisp_tool_count (); plugin_index++)
    print_formatted ("tool %s: %s (%s)\n", lisp_tool_at (plugin_index)->name,
                     lisp_tool_at (plugin_index)->description,
                     lisp_tool_at (plugin_index)->source);
}

static void
handle_memory_command (void)
{
  const char *listing = memory_listing ();

  if (listing[0] == 0)
    print_formatted ("No memory saved for this workspace yet.\n");
  else
    print_formatted ("Saved memory, read-only, one fact per line:\n%s", listing);
}

/* Fold the older half of the conversation, between subtasks:
   system messages stay, groups stay whole, and enough recent
   context remains that the next request still has a user turn. */
static void
handle_compact_command (void)
{
  size_t start = 0;
  size_t end;

  while (start < msg_count () && msg_at (start)->role == ROLE_SYSTEM)
    start++;
  end = start + (msg_count () - start) / 2;
  while (end < msg_count () && msg_at (end)->role == ROLE_TOOL)
    end++;
  {
    int kept_user = 0;
    size_t index;

    for (index = end; index < msg_count (); index++)
      if (msg_at (index)->role == ROLE_USER)
        kept_user = 1;
    if (!kept_user)
      end = start;
  }
  if (end <= start)
    print_formatted ("[context] Too little conversation to compact safely yet.\n");
  else if (msg_compact (start, end) > 0)
    msg_note_compaction ();
}

/* Bare /model reports; a name switches from the next request on.
   The conversation keeps its history: only the request header
   changes, so a mid-session model swap costs no context. */
static void
handle_model_command (char *name)
{
  size_t name_length;

  trim_spaces (name);
  name_length = strlen (name);
  if (name_length == 0)
    print_formatted ("[model: %s]\n", model);
  else if (name_length >= sizeof (model))
    print_formatted ("error: model name must be shorter than %zu bytes\n", sizeof (model));
  else
    {
      memcpy (model, name, name_length + 1);
      msg_set_model (model);
      request_set_model (model);
      print_formatted ("[model is now %s]\n", model);
    }
}

/* Bare /wrapup reports the wrap-up grace; a count or off
   re-points it from the next prompt on — the runtime twin of the
   startup AI_WRAPUP_ROUNDS parse, which reads the setting once before
   the loop. The value only matters at a turn's start, where the
   ladder re-arms, and a line typed while a round runs steers instead
   of commanding, so there is no mid-turn switch to race. Off collapses
   the grace to the single toolless final request, never to a stop
   without one: the final reply always exists. */
static void
handle_wrapup_command (char *argument)
{
  char *end;
  long rounds;

  trim_spaces (argument);
  if (argument[0] == 0)
    {
      if (wrapup_rounds > 0)
        print_formatted ("[wrapup: %d rounds]\n", wrapup_rounds);
      else
        print_formatted ("[wrapup: off]\n");
      return;
    }
  if (strcmp (argument, "off") == 0)
    rounds = 0;
  else
    {
      errno = 0;
      rounds = strtol (argument, &end, 10);
      if (errno == ERANGE || end == argument || *end != 0 || rounds < 0 || rounds > MAX_TOOL_ROUNDS)
        {
          print_formatted ("error: /wrapup wants a round count 0-%d or off\n", MAX_TOOL_ROUNDS);
          return;
        }
    }
  wrapup_rounds = (int)rounds;
  if (wrapup_rounds > 0)
    print_formatted ("[wrapup: %d rounds from the next prompt]\n", wrapup_rounds);
  else
    print_formatted ("[wrapup: off from the next prompt]\n");
}

static void
handle_help_command (void)
{
  print_formatted ("Commands:\n"
                   "/new            reset context\n"
                   "/compact        fold old context into a summary\n"
                   "/export [file]  write the conversation as Markdown\n"
                   "/force          no need allow\n"
                   "/untrust [word] remove trusted command words\n"
                   "/quiet          hide command output, keep lines and statuses\n"
                   "/ask            toggle whether the model may ask you questions\n"
                   "/refresh        restore terminal charset\n"
                   "/model <name>   switch model\n"
                   "/wrapup [n|off] set wrap-up grace rounds, off keeps the final reply\n"
                   "/btw <question> ask the model a side question\n"
                   "/skills         list skills\n"
                   "/skill <name>   load a skill\n"
                   "/memory         list saved memories\n"
                   "/status         show workspace, tree, last commit, and jobs\n"
                   "/plugins        list Lisp-defined commands and tools\n"
                   "/file <path>    attach a text file to the next prompt\n"
                   "@ <path>        same as /file\n"
                   "! <command>     run shell command\n"
                   "/exit, /quit    exit\n");
}

#define STATUS_TREE_LINES 10

/* One read-only git probe in the process's working directory: the
   prompt loop runs after the workspace is entered, so plain git
   commands already see the right tree. Anything but a clean exit 0 —
   no repository, no git — reads as failure and the caller drops
   that part silently, the same verdict rule as the landing line's
   tree probe. */
static int
status_git_probe (const char *command, char *chunk, size_t capacity)
{
  FILE *pipe = popen (command, "r");
  size_t got;
  int status;

  if (pipe == NULL)
    return 0;
  got = fread (chunk, 1, capacity - 1, pipe);
  status = pclose (pipe);
  chunk[got] = 0;
  return WIFEXITED (status) && WEXITSTATUS (status) == 0;
}

/* The tree part of /status: a clean tree says so; a busy one prints
   its last entries with the dropped count in front — one screen,
   not a dump. */
static void
status_print_tree (const char *chunk)
{
  const char *cursor = chunk;
  size_t total = 0;
  size_t skip;
  size_t index = 0;

  while (*cursor != 0)
    {
      total++;
      cursor += strcspn (cursor, "\n");
      if (*cursor == '\n')
        cursor++;
    }
  if (total == 0)
    {
      print_formatted ("[status] tree clean\n");
      return;
    }
  print_formatted ("[status] tree: %d %s\n", (int) total,
                   total == 1 ? "entry" : "entries");
  skip = total > STATUS_TREE_LINES ? total - STATUS_TREE_LINES : 0;
  if (skip > 0)
    print_formatted ("… %d more\n", (int) skip);
  cursor = chunk;
  while (*cursor != 0)
    {
      size_t length = strcspn (cursor, "\n");

      if (index >= skip)
        print_formatted ("%.*s\n", (int) length, cursor);
      index++;
      cursor += length;
      if (*cursor == '\n')
        cursor++;
    }
}

/* /status is what the idle prompt answers to "where does this run
   stand": the workspace root and session name it runs under, the
   last landed commit, the working tree bounded to one screen, and
   the live job table read straight from the engine rather than
   through a tool call. The workspace, session, and git lines drop
   out quietly when they do not apply — without -C, without a
   session name, outside a repository — while the job part always
   reports, even when it reports none. */
static void
handle_status_command (void)
{
  char tree[MAX_LINE];
  char subject[MAX_LINE];
  char listing[MAX_JOBS * 720 + 64];
  const char *workspace = cli_workspace_directory ();
  const char *session = session_name ();

  if (workspace != NULL && workspace[0] != 0)
    print_formatted ("[status] workspace: %s\n", workspace);
  if (session[0] != 0)
    print_formatted ("[status] session: %s\n", session);
  if (status_git_probe ("git status --short 2>/dev/null", tree, sizeof (tree)))
    {
      if (status_git_probe ("git log -1 --pretty=%s 2>/dev/null", subject,
                            sizeof (subject)))
        {
          subject[strcspn (subject, "\n")] = 0;
          if (subject[0] != 0)
            print_formatted ("[status] last commit: %s\n", subject);
        }
      status_print_tree (tree);
    }
  reap_jobs ();
  if (jobs_list (listing, sizeof (listing)) == 0)
    print_formatted ("[status] no jobs\n");
  else
    {
      const char *line = listing;

      while (*line != 0)
        {
          size_t length = strcspn (line, "\n");

          print_formatted ("%.*s\n", (int) length, line);
          line += length;
          if (*line == '\n')
            line++;
        }
    }
}

/* /export renders the live store, so it works without a saved
   session too; an explicit path beats the default beside the
   transcript. */
static void
handle_export_command (const char *cursor)
{
  char argument[MAX_PATH];
  size_t length;

  while (*cursor == ' ' || *cursor == '\t')
    cursor++;
  length = strlen (cursor);
  if (length >= sizeof (argument))
    {
      print_formatted ("[export] path is too long\n");
      return;
    }
  memcpy (argument, cursor, length + 1);
  while (length > 0
         && (argument[length - 1] == ' '
             || argument[length - 1] == '\t'))
    argument[--length] = 0;
  export_conversation (length > 0 ? argument : NULL);
}

/* Exit-cause record: a catchable fatal signal appends one line to
   ~/.ai/exit-causes.log before the default disposition kills this
   process, so the cause outlives the terminal that would otherwise
   take every on-screen clue with it. The log opens once at startup,
   long before a crash could arrive, and the handler stays
   async-signal-safe: one append write, no stdio, then the default
   disposition, so a waitpid reaper still sees the terminating
   signal. */
static int cause_fd = -1;

/* "frontend pid " or "backend pid ": fixed by the registration call,
   with its length, so the handler only stitches numbers onto it. */
static char cause_prefix[24];
static int cause_prefix_length;

/* The fixed text between the pid and the signal number. */
static const char cause_connector[] = " died on signal ";

/* Decimal without stdio: the handler may not call printf. */
static int
format_decimal (char *buffer, int value)
{
  char digits[10];
  int count = 0;
  int index;

  while (value > 0)
    {
      digits[count++] = (char) ('0' + value % 10);
      value /= 10;
    }
  if (count == 0)
    digits[count++] = '0';
  for (index = 0; index < count; index++)
    buffer[index] = digits[count - index - 1];
  return count;
}

/* Opens the append-only log, creating ~/.ai first when a fresh home
   lacks it; any failure leaves cause_fd at -1 and the rest of the run
   unchanged. */
static void
open_cause_log (const char *role)
{
  const char *home = getenv ("HOME");
  char path[4096];
  int length;

  if (home == NULL || home[0] == 0)
    return;
  if (snprintf (path, sizeof (path), "%s/.ai", home)
      >= (int) sizeof (path))
    return;
  mkdir (path, 0700);
  if (snprintf (path, sizeof (path), "%s/.ai/exit-causes.log", home)
      >= (int) sizeof (path))
    return;
  length = snprintf (cause_prefix, sizeof (cause_prefix), "%s pid ", role);
  if (length < 0 || length >= (int) sizeof (cause_prefix))
    return;
  cause_prefix_length = length;
  cause_fd = open (path, O_WRONLY | O_CREAT | O_APPEND, 0600);
  if (cause_fd < 0)
    cause_fd = -1;
}

static void
on_fatal_signal (int signal_number)
{
  char line[64];
  int length;

  if (cause_fd >= 0)
    {
      length = cause_prefix_length;
      memcpy (line, cause_prefix, (size_t) length);
      length += format_decimal (line + length, (int) getpid ());
      memcpy (line + length, cause_connector, sizeof (cause_connector) - 1);
      length += (int) sizeof (cause_connector) - 1;
      length += format_decimal (line + length, signal_number);
      line[length++] = '\n';
      if (write (cause_fd, line, (size_t) length) < 0)
        {
          /* Best effort: a lost line must not turn the fatal path
             into a second fault before the default disposition
             runs. */
        }
    }
  signal (signal_number, SIG_DFL);
  raise (signal_number);
}

int
ai_main (int argc, char **argv)
{
  static char prompt[MAX_INITIAL_PROMPT];
  int turn_status;
  int status;

  /* Standalone one-shots and the TUI's spawned backend both pass
     through here: install the cause record before argument parsing
     and configuration, which can block reading a prompt from stdin
     before the first request, so a catchable fatal signal anywhere
     in the run leaves a line in the shared log and then dies by the
     default disposition. */
  open_cause_log ("backend");
  signal (SIGSEGV, on_fatal_signal);
  signal (SIGABRT, on_fatal_signal);
  signal (SIGBUS, on_fatal_signal);
  status = prepare_conversation (argc, argv);
  if (status != START_NEXT)
    return status;
  status = start_lisp_and_session (prompt, sizeof (prompt));
  if (status != 0)
    return status;
  /* --btw spends the whole run on one side question, asked before any
     [You] prompt could appear. The handler's return is the exit code
     for the answer and an ESC cancel; a failed wait keeps whatever a
     signal or timeout already recorded, exactly as a -e run does. */
  if (cli_btw_question () != NULL)
    {
      /* The accessor reads const to keep the CLI surface read-only, but
         the question's storage is argv memory, which the handler may
         trim in place exactly as it trims the interactive prompt. */
      status = handle_btw_command ((char *) cli_btw_question ());
      if (status >= 0)
        return status;
      return agent_exit_status != EXIT_SUCCESS ? agent_exit_status : EXIT_FAILURE;
    }
  for (;;)
    {
      /* A signal that lands between the prompt draw and the blocking read
         would otherwise be swallowed; Ctrl+C at an idle prompt still exits. */
      if (!one_shot && interrupted)
        break;
      if (one_shot)
        ;
      else if (steering_read_multiline ("\n[You]: ", "[...]: ", prompt, sizeof (prompt)) < 0)
        break;
      if (prompt[0] == 0)
        continue;
      if (!one_shot && prompt[0] == '!')
        {
          if (cli_no_shell ())
            print_formatted ("error: shell commands are disabled by --no-shell\n");
          else
            run_shell_prompt (prompt + 1);
          continue;
        }
      if (!one_shot && prompt[0] == '@')
        {
          handle_file_command (prompt + 1);
          continue;
        }
      if (!one_shot && (strcmp (prompt, "/exit") == 0 || strcmp (prompt, "/quit") == 0))
        break;
      if (!one_shot && strcmp (prompt, "/new") == 0)
        {
          conversation_reset ();
          steering_clear ();
          session_restart ();
          tool_undo_clear ();
          print_formatted ("[context reset]\n");
          continue;
        }
      if (!one_shot && strncmp (prompt, "/undo", 5) == 0
          && (prompt[5] == 0 || prompt[5] == ' '))
        {
          handle_undo_command (prompt[5] == 0 ? "" : prompt + 6);
          continue;
        }
      if (!one_shot && strcmp (prompt, "/force") == 0)
        {
          full_access = !full_access;
          print_formatted ("[force mode is now %s]\n", full_access ? "ON; commands run without approval" : "OFF");
          continue;
        }
      if (!one_shot && strcmp (prompt, "/quiet") == 0)
        {
          /* The clean layout, the same one in the plain terminal and the
             TUI: AI command and tool output folds on screen — command
             lines, exit statuses, and tool markers stay — so the scroll
             stays a conversation. The fold is display-only (the model
             still gets its full bounded tail), and ! commands the human
             typed never fold. */
          handle_quiet_command ();
          continue;
        }
      if (!one_shot && strcmp (prompt, "/ask") == 0)
        {
          ask_user_enabled = handle_ask_command (ask_user_enabled);
          continue;
        }
      if (!one_shot && strcmp (prompt, "/refresh") == 0)
        {
          handle_refresh_command (ui_mode);
          continue;
        }
      if (!one_shot && strcmp (prompt, "/skills") == 0)
        {
          handle_skills_command ();
          continue;
        }
      if (!one_shot && strcmp (prompt, "/plugins") == 0)
        {
          handle_plugins_command ();
          continue;
        }
      if (!one_shot && strncmp (prompt, "/skill", 6) == 0)
        {
          if (prompt[6] == ' ')
            handle_skill_command (prompt + 7);
          else
            print_formatted ("usage: /skill <name>; /skills lists them\n");
          continue;
        }
      if (!one_shot && strcmp (prompt, "/memory") == 0)
        {
          handle_memory_command ();
          continue;
        }
      if (!one_shot && strcmp (prompt, "/status") == 0)
        {
          handle_status_command ();
          continue;
        }
      if (!one_shot && strncmp (prompt, "/file", 5) == 0)
        {
          if (prompt[5] == ' ')
            handle_file_command (prompt + 6);
          else
            print_formatted ("usage: /file <path> or @ <path> attaches the file to the next prompt\n");
          continue;
        }
      if (!one_shot && strcmp (prompt, "/compact") == 0)
        {
          handle_compact_command ();
          continue;
        }
      if (!one_shot && strncmp (prompt, "/btw", 4) == 0)
        {
          if (prompt[4] == ' ')
            handle_btw_command (prompt + 5);
          else
            print_formatted ("usage: /btw <question> asks the model one side question\n");
          continue;
        }
      if (!one_shot && strncmp (prompt, "/model", 6) == 0 && (prompt[6] == 0 || prompt[6] == ' '))
        {
          handle_model_command (prompt + 6);
          continue;
        }
      if (!one_shot && strncmp (prompt, "/wrapup", 7) == 0
          && (prompt[7] == 0 || prompt[7] == ' ' || prompt[7] == '\t'))
        {
          handle_wrapup_command (prompt + 7);
          continue;
        }
      if (!one_shot && strcmp (prompt, "/help") == 0)
        {
          handle_help_command ();
          continue;
        }
      if (!one_shot && strncmp (prompt, "/export", 7) == 0
          && (prompt[7] == 0 || prompt[7] == ' ' || prompt[7] == '\t'))
        {
          handle_export_command (prompt + 7);
          continue;
        }
      /* /untrust edits the session trust list: the bare form forgets
         every trusted word, /untrust <word> forgets one entry. Words
         that were never trusted say so instead of failing silently. */
      if (!one_shot && strncmp (prompt, "/untrust", 8) == 0
          && (prompt[8] == 0 || prompt[8] == ' ' || prompt[8] == '\t'))
        {
          handle_untrust_command (prompt + 8);
          continue;
        }
      /* Lisp-defined commands run after every built-in, so /new, /model,
         and friends stay reserved; a /line no plugin registered still
         becomes a prompt for the model. */
      if (!one_shot && prompt[0] == '/' && lisp_dispatch_prompt (prompt))
        continue;
      /* Attachments queue until the next real prompt; command lines are
         never their carrier, so this runs after the dispatches above. */
      if (!one_shot && attachment_count != 0)
        {
          char combined[MAX_INITIAL_PROMPT];
          Buffer initial_prompt = { combined, sizeof (combined), 0 };

          if (prompt_build_with_attachments (prompt, &initial_prompt, attachment_paths, attachment_count) < 0)
            break;
          memcpy (prompt, combined, sizeof (prompt));
        }
      if (msg_add_text ("user", prompt, 0) < 0)
        {
          print_formatted ("error: prompt cannot fit in the conversation\n");
          continue;
        }
      if (!one_shot)
        attachment_count = 0;
      turn_status = run_conversation_turn ();
      if (turn_status == TURN_NEXT)
        continue;
      if (turn_status != TURN_DONE)
        return turn_status;
      if (one_shot)
        break;
    }
  if (!one_shot)
    {
      /* The final idle prompt's parting answer: what this session
         landed, printed before the exit summary. */
      run_landing_report ();
      msg_print_usage_summary ();
      print_formatted ("\n[bye]\n");
    }
  if (one_shot && subagent_depth)
    {
      /* A delegated child's parting report: the edits it landed. The
         parent's task drain reads this line back out of the captured
         output tail, so a delegation's landed edits join this
         conversation's patch count — the working indicators and the
         zero-edit ladder see them the moment the slot settles. This is
         the child's last output line, so the bounded tail always still
         holds it; a child that dies without reaching here reports
         nothing and counts as zero. */
      print_formatted ("[subagent] landed %d edit(s)\n",
                       dispatch_patches_applied ());
    }
  return 0;
}
