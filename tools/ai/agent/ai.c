/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE

#include <errno.h>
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
#include "session.h"
#include "steering.h"
#include "state.h"
#include "transport.h"
#include "cli.h"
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
/* Successful search_replace calls this conversation. The wrap-up notice
   reads it to name a reading-only stall: rounds spent collecting with
   nothing landed yet. */
static int patches_applied;
/* reasoning_effort value sent with every request, or empty to let the
   model decide. The level is off, low, high, or max, taken from
   AI_THINKING or --think and matched case-insensitively; off is stored
   as none, which asks the model not to think at all. */
static char thinking_effort[8];
static int streaming_enabled = 1;
static int landlock_enabled = 1;
/* --no-shell analyst mode: no terminal or job tools, file tools and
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

static int
add_skills_message (void)
{
  char content[MESSAGE_SIZE];
  Buffer buffer = { content, sizeof (content), 0 };
  const char *global_base = NULL;
  int index;

  if (skill_count () == 0)
    return 0;
  for (index = 0; index < skill_count () && global_base == NULL; index++)
    if (strcmp (skill_at (index)->base, SKILLS_DIR) != 0)
      global_base = skill_at (index)->base;
  if (global_base == NULL)
    {
      if (buffer_append_string (&buffer, "Skills available under " SKILLS_DIR "/<skill>/SKILL.md:\n") < 0)
        return -1;
    }
  else if (buffer_append_formatted (&buffer, "Skills available under " SKILLS_DIR "/<skill>/SKILL.md "
                                              "(project) or %s/<skill>/SKILL.md (user):\n",
                                    global_base)
           < 0)
    return -1;
  for (index = 0; index < skill_count (); index++)
    {
      const Skill *skill = skill_at (index);

      if (strcmp (skill->name, skill->directory) == 0)
        {
          if (buffer_append_formatted (&buffer, "- %s: %s\n", skill->name, skill->description) < 0)
            return -1;
        }
      else if (buffer_append_formatted (&buffer, "- %s (%s): %s\n", skill->name, skill->directory,
                                        skill->description)
               < 0)
        return -1;
    }
  if (global_base != NULL)
    {
      if (buffer_append_string (&buffer, "User-level skills live outside a -C workspace; there, ask the "
                                         "human to run /skill <name> to inject one. ")
          < 0)
        return -1;
    }
  if (buffer_append_string (&buffer, "When a task matches a skill, read its SKILL.md "
                                     "with read_file and follow its "
                                     "instructions before acting.")
      < 0)
    return -1;
  if (buffer.length >= sizeof (content))
    return -1;
  content[buffer.length] = 0;
  return msg_add_text ("system", content, 1);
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

static int
add_workspace_message (void)
{
  const char *directory = cli_workspace_directory () != NULL ? workspace_root : current_directory;
  char content[PATH_MAX + 128];

  if (cli_workspace_directory () != NULL)
    snprintf (content, sizeof (content),
              "Working directory: %s. The workspace is scoped; commands that reference paths outside it are rejected.\n",
              directory);
  else
    snprintf (content, sizeof (content), "Working directory: %s. Commands run from this directory.\n", directory);
  return msg_add_text ("system", content, 1);
}

/* The saved-memory listing rides as a system message right after the
   skills, so every conversation, fresh or resumed, starts knowing which
   durable facts exist and where their bodies live. */
static int
add_memory_message (void)
{
  const char *directory = memory_directory ();
  const char *listing = memory_listing ();
  char content[MEMORY_LISTING_SIZE + PATH_MAX + 256];

  if (listing[0] == 0 || directory == NULL)
    return 0;
  snprintf (content, sizeof (content),
            "Durable memory for this workspace lives in %s. One fact per line, as - [name](name.md) - "
            "description:\n%s\nRead a fact's full body with read_file on <name>.md inside that directory; "
            "it is the only path outside the workspace read_file opens. The memory tool saves and deletes "
            "these facts.",
            directory, listing);
  return msg_add_text ("system", content, 1);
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
  patches_applied = 0;
  if (msg_add_text ("system", prompt_system (), 1) < 0 || add_workspace_message () < 0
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
build_request (char *request, size_t capacity, size_t *length)
{
  Buffer buffer = { request, capacity, 0 };
  size_t index;

  if (buffer_append_string (&buffer, "{\"model\":") < 0 || append_json_text (&buffer, model) < 0
      || buffer_append_string (&buffer, ",\"messages\":[") < 0)
    return -1;
  for (index = 0; index < msg_count (); index++)
    {
      const Message *message = msg_at (index);

      if (index != 0 && buffer_append_string (&buffer, ",") < 0)
        return -1;
      if (buffer_append (&buffer, message->json, message->length) < 0)
        return -1;
    }
  if (msg_append_context (&buffer) < 0)
    return -1;
  if (buffer_append_string (&buffer, "],\"tools\":[{\"type\":\"function\",\"function\":{"
                                     "\"name\":\"read_file\",\"description\":"
                                     "\"Read one text file inside the workspace and return numbered lines. "
                                     "Cheaper and safer than cat: no shell quoting and no approval needed. "
                                     "Files read this session are pinned in the [read this session] ledger "
                                     "in every request; do not re-read one it lists. A status that reports "
                                     "a line range means the file continues past the last returned line; "
                                     "continue reading with offset.\","
                                     "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                     "\"path\":{\"type\":\"string\",\"description\":"
                                     "\"File path relative to the workspace, or absolute inside it.\"},"
                                     "\"offset\":{\"type\":\"integer\",\"description\":"
                                     "\"First line to return, 1-based; default 1.\"},"
                                     "\"limit\":{\"type\":\"integer\",\"description\":"
                                     "\"Maximum number of lines to return; default unlimited.\"}},"
                                     "\"required\":[\"path\"]}}},"
                                     "{\"type\":\"function\",\"function\":{"
                                     "\"name\":\"list_dir\",\"description\":"
                                     "\"List one directory inside the workspace: sorted entries with type and size. "
                                     "Cheaper and safer than ls: no approval needed. Listings join the [read "
                                     "this session] ledger.\","
                                     "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                     "\"path\":{\"type\":\"string\",\"description\":"
                                     "\"Directory path relative to the workspace, or absolute inside it.\"}},"
                                     "\"required\":[\"path\"]}}},"
                                     "{\"type\":\"function\",\"function\":{"
                                     "\"name\":\"search_replace\",\"description\":"
                                     "\"Edit files with whole-line SEARCH/REPLACE hunks, for example:\\n"
                                     "notes.txt\\n"
                                     "<<<<<<< SEARCH\\n"
                                     "intro line\\n"
                                     "=======\\n"
                                     "introduction line\\n"
                                     ">>>>>>> REPLACE\\n"
                                     "Provide the file path on its own line, then blocks of "
                                     "'<<<<<<< SEARCH', the exact existing lines, '=======', "
                                     "the replacement lines, '>>>>>>> REPLACE'. Copy the SEARCH lines byte for byte, "
                                     "indentation included: a tab is not spaces. SEARCH must match exactly one "
                                     "location; an empty SEARCH block creates a new file; an empty REPLACE block "
                                     "deletes the matched lines. Several hunks and several files per call are fine.\","
                                     "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                     "\"patch\":{\"type\":\"string\",\"description\":"
                                     "\"The full SEARCH/REPLACE patch text.\"}},"
                                     "\"required\":[\"patch\"]}}},"
                                     "{\"type\":\"function\",\"function\":{"
                                     "\"name\":\"task_state\",\"description\":"
                                     "\"Maintain the session's structured task list: declare the full list once with "
                                     "replace, then keep it current with updates as each step starts, completes, or "
                                     "fails. The agent validates ids, statuses, and dependencies (cycles are "
                                     "rejected), computes which tasks are blocked, and pins the current list into "
                                     "every later request, so it survives context pruning across long tasks. Give "
                                     "exactly one of replace or updates per call: replace swaps the whole list (an "
                                     "empty array clears it), updates change tasks in order - an existing id edits "
                                     "the fields given, a fresh id with a title adds a task. A task's optional "
                                     "notes carry the anchors, function names, and hunk shapes a later round "
                                     "needs after context pruning - pointers, never file contents.\","
                                     "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                     "\"replace\":{\"type\":\"array\",\"description\":"
                                     "\"The complete task list.\","
                                     "\"items\":{\"type\":\"object\",\"properties\":{"
                                     "\"id\":{\"type\":\"integer\",\"description\":"
                                     "\"Stable task id, 1-9999.\"},"
                                     "\"title\":{\"type\":\"string\",\"description\":"
                                     "\"One-line task description.\"},"
                                     "\"status\":{\"type\":\"string\",\"enum\":[\"pending\",\"in_progress\",\"done\",\"failed\"],"
                                     "\"description\":\"Initial status; default pending.\"},"
                                     "\"depends\":{\"type\":\"array\",\"items\":{\"type\":\"integer\"},"
                                     "\"description\":\"Ids of tasks that must be done before this one.\"},"
                                     "\"notes\":{\"type\":\"string\",\"description\":"
                                     "\"Optional working notes: anchors, function names, hunk shape - pointers, never file contents.\"}},"
                                     "\"required\":[\"id\",\"title\"]}},"
                                     "\"updates\":{\"type\":\"array\",\"description\":"
                                     "\"Incremental changes applied in order.\","
                                     "\"items\":{\"type\":\"object\",\"properties\":{"
                                     "\"id\":{\"type\":\"integer\",\"description\":"
                                     "\"Existing task id to edit, or a fresh id to add when a title is given.\"},"
                                     "\"title\":{\"type\":\"string\",\"description\":"
                                     "\"New title for the task.\"},"
                                     "\"status\":{\"type\":\"string\",\"enum\":[\"pending\",\"in_progress\",\"done\",\"failed\"]},"
                                     "\"depends\":{\"type\":\"array\",\"items\":{\"type\":\"integer\"},"
                                     "\"description\":\"Replaces the task's dependencies.\"},"
                                     "\"notes\":{\"type\":\"string\",\"description\":"
                                     "\"Replaces the task's notes.\"}},"
                                     "\"required\":[\"id\"]}}}}}}")
      < 0)
    return -1;
  /* The shell-touching tools disappear under --no-shell, leaving the
     read-only analyst set. */
  if (!cli_no_shell ()
      && buffer_append_string (&buffer, ",{\"type\":\"function\",\"function\":{"
                                        "\"name\":\"run_terminal_command\",\"description\":"
                                        "\"Execute one shell command on the user's host and return bounded live "
                                        "output. Do not use cat, head, tail, sed, awk, or echo to read or write "
                                        "files in the workspace - use read_file (its offset and limit cover line "
                                        "ranges) and search_replace instead; head, tail, awk, or sed in a pipe "
                                        "to bound or reshape another command's output, and reading paths "
                                        "outside the workspace such as job logs, stay here. Prefer rg and fd "
                                        "over grep and find.\","
                                        "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                        "\"command\":{\"type\":\"string\",\"description\":"
                                        "\"The complete shell command to execute.\"}},"
                                        "\"required\":[\"command\"]}}},"
                                        "{\"type\":\"function\",\"function\":{"
                                        "\"name\":\"start_job\",\"description\":"
                                        "\"Start one long-running command (test suite, build) as a background job "
                                        "and return immediately as job:N started. The job runs in its own session "
                                        "with stdin at EOF, so it never reads the agent's terminal; output "
                                        "appends to the job log; poll with job_status. Jobs are exempt from the "
                                        "command timeout and keep the same approval and workspace rules as "
                                        "foreground commands.\","
                                        "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                        "\"command\":{\"type\":\"string\",\"description\":"
                                        "\"The complete shell command to run in the background.\"}},"
                                        "\"required\":[\"command\"]}}},"
                                        "{\"type\":\"function\",\"function\":{"
                                        "\"name\":\"job_status\",\"description\":"
                                        "\"Report background jobs: with no id a one-line-per-job summary plus the "
                                        "last few log lines of each running job, with id the state (running, "
                                        "paused, exited, or stopped), elapsed time, and the bounded tail of its "
                                        "log. Read-only, no approval needed.\","
                                        "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                        "\"id\":{\"type\":\"integer\",\"description\":"
                                        "\"Job id returned by start_job; omit to list all jobs.\"}}}}},"
                                        "{\"type\":\"function\",\"function\":{"
                                        "\"name\":\"stop_job\",\"description\":"
                                        "\"Stop one background job: SIGCONT first so a job-control-stopped child "
                                        "receives the SIGTERM, then SIGTERM to its process group and SIGKILL "
                                        "after a grace second. Needs approval, like running a command.\","
                                        "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                        "\"id\":{\"type\":\"integer\",\"description\":"
                                        "\"Job id returned by start_job.\"}},"
                                        "\"required\":[\"id\"]}}}")
      < 0)
    return -1;
  /* Durable memory stays visible in every run, subagents included: the
     store is per-workspace, not per-conversation. */
  if (buffer_append_string (&buffer, ",{\"type\":\"function\",\"function\":{"
                                        "\"name\":\"memory\",\"description\":"
                                        "\"Save or delete one durable memory fact for this workspace. "
                                        "action save takes name (kebab-case, at most 64 bytes), "
                                        "description (at most 512 bytes), and content (at most 8192 "
                                        "bytes); action delete takes name. Save durable facts the "
                                        "workspace will need across conversations, never credentials, "
                                        "keys, or verbatim output.\","
                                        "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                        "\"action\":{\"type\":\"string\",\"description\":"
                                        "\"save or delete\"},"
                                        "\"name\":{\"type\":\"string\",\"description\":"
                                        "\"Kebab-case fact name.\"},"
                                        "\"description\":{\"type\":\"string\",\"description\":"
                                        "\"One line naming what the fact covers.\"},"
                                        "\"content\":{\"type\":\"string\",\"description\":"
                                        "\"The full fact body, at most 8192 bytes.\"}},"
                                        "\"required\":[\"action\",\"name\"]}}}")
      < 0)
    return -1;
  /* Delegation never nests: subagents do not see the task tool. */
  if (!subagent_depth
      && buffer_append_string (&buffer, ",{\"type\":\"function\",\"function\":{"
                                        "\"name\":\"task\",\"description\":"
                                        "\"Delegate one self-contained subtask to a fresh nested agent with its own "
                                        "empty context. Write the complete brief: goal, constraints, and exactly "
                                        "what to report back; the subagent cannot see this conversation and its "
                                        "whole output tail becomes the tool result. Depth is limited to one level "
                                        "and a delegation costs a full agent run.\","
                                        "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                        "\"prompt\":{\"type\":\"string\",\"description\":"
                                        "\"The complete, self-contained subtask prompt.\"}},"
                                        "\"required\":[\"prompt\"]}}}")
      < 0)
    return -1;
  /* The human-in-the-loop tool, gated like task: subagents never carry
     it (the brief they were delegated is their only question channel),
     and a --no-ask run or an /ask-off session drops it, so the model
     never plans around a channel nobody answers. */
  if (!subagent_depth && ask_user_enabled && !cli_no_ask ()
      && buffer_append_string (&buffer, ",{\"type\":\"function\",\"function\":{"
                                        "\"name\":\"ask_user\",\"description\":"
                                        "\"Ask the human user one specific question mid-run, when "
                                        "blocked on information only the user has. Only call "
                                        "ask_user when a request has genuine architectural "
                                        "ambiguity or destructive trade-offs. For clear tasks, "
                                        "act immediately. Before editing 3+ files, populate "
                                        "task_state with dependency-ordered steps and put target "
                                        "files/functions in notes. The answer arrives as the "
                                        "tool result and the run continues. When the tool "
                                        "reports no human is reachable, choose the safest "
                                        "reasonable course and state the assumption. One "
                                        "question per call, at most 2048 bytes; never bundle "
                                        "several.\","
                                        "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                        "\"question\":{\"type\":\"string\",\"description\":"
                                        "\"One specific question, at most 2048 bytes.\"}},"
                                        "\"required\":[\"question\"]}}}")
      < 0)
    return -1;

  /* Plugin tools ride the same array: one function entry per registered
     Lisp tool, with its description and its declared parameters as plain
     string properties. --no-lisp-tools strips them for runs that want
     the built-in set only, mirroring --no-shell. */
  {
    size_t tool_index;

    for (tool_index = 0; !cli_no_lisp_tools () && tool_index < lisp_tool_count ();
         tool_index++)
      {
        const LispTool *tool = lisp_tool_at (tool_index);
        size_t parameter_index;

        if (buffer_append_string (&buffer, ",{\"type\":\"function\",\"function\":{") < 0
            || buffer_append_string (&buffer, "\"name\":") < 0
            || append_json_text (&buffer, tool->name) < 0
            || buffer_append_string (&buffer, ",\"description\":") < 0
            || append_json_text (&buffer, tool->description) < 0
            || buffer_append_string (&buffer, ",\"parameters\":{\"type\":\"object\",") < 0
            || buffer_append_string (&buffer, "\"properties\":{") < 0)
          return -1;
        for (parameter_index = 0; parameter_index < tool->parameter_count; parameter_index++)
          {
            if (buffer_append_string (&buffer, parameter_index > 0 ? "," : "") < 0
                || append_json_text (&buffer, tool->parameters[parameter_index]) < 0
                || buffer_append_string (&buffer, ":{\"type\":\"string\"}") < 0)
              return -1;
          }
        if (buffer_append_string (&buffer, "}") < 0)
          return -1;
        if (tool->parameter_count > 0)
          {
            if (buffer_append_string (&buffer, ",\"required\":[") < 0)
              return -1;
            for (parameter_index = 0; parameter_index < tool->parameter_count; parameter_index++)
              {
                if (buffer_append_string (&buffer, parameter_index > 0 ? "," : "") < 0
                    || append_json_text (&buffer, tool->parameters[parameter_index]) < 0)
                  return -1;
              }
            if (buffer_append_string (&buffer, "]") < 0)
              return -1;
          }
        if (buffer_append_string (&buffer, "}}}") < 0)
          return -1;
      }
  }
  if (buffer_append_string (&buffer, "],\"tool_choice\":\"auto\"") < 0)
    return -1;
  if (thinking_effort[0] != 0
      && (buffer_append_string (&buffer, ",\"reasoning_effort\":") < 0
          || append_json_text (&buffer, thinking_effort) < 0))
    return -1;
  if (buffer_append_string (&buffer, streaming_enabled ? ",\"stream\":true}" : "}") < 0)
    return -1;
  *length = buffer.length;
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

/* Read the last `capacity` bytes of a job log for job_status; bytes
   before that are counted as dropped so the model knows the tail rule. */
static size_t
read_log_tail (const char *path, char *buffer, size_t capacity, size_t *dropped)
{
  FILE *log = fopen (path, "rb");
  long size;
  size_t got = 0;

  *dropped = 0;
  if (log == NULL)
    return 0;
  if (fseek (log, 0, SEEK_END) == 0)
    {
      size = ftell (log);
      if (size > (long)capacity)
        {
          *dropped = (size_t)size - capacity;
          fseek (log, - (long)capacity, SEEK_END);
        }
      else
        fseek (log, 0, SEEK_SET);
      got = fread (buffer, 1, capacity, log);
    }
  fclose (log);
  return got;
}

static int
append_bounded_output (const ToolCall *call, const char *prefix, const char *output, size_t output_length,
                       size_t dropped)
{
  char prefix_text[MAX_LINE];
  char drop_text[64];
  size_t tail = MODEL_OUTPUT_SIZE;
  size_t start;
  size_t prefix_length;

  if (dropped > 0)
    snprintf (drop_text, sizeof (drop_text), "[... first %zu bytes dropped]\n", dropped);
  else
    drop_text[0] = 0;
  for (;;)
    {
      start = output_length > tail ? output_length - tail : 0;
      /* A byte-aligned tail cut can split one UTF-8 character in half, and
         the broken leading byte would then be quoted as \xNN noise even
         though the output itself is valid UTF-8: step to the next sequence
         start. */
      while (start < output_length && ((unsigned char)output[start] & 0xC0) == 0x80)
        start++;
      prefix_length = (size_t)snprintf (prefix_text, sizeof (prefix_text), "%s\n%s%s", prefix, drop_text,
                                        start != 0 ? "[output tail]\n" : "");
      if (prefix_length >= sizeof (prefix_text))
        return -1;
      if (toolcall_append_output (call, prefix_text, output + start, output_length - start) == 0)
        return 0;
      if (tail <= 256)
        return toolcall_append_result (call, "Command output could not be represented within the bounded context.");
      tail /= 2;
    }
}

/* The task_state tool only moves agent-held state, so it needs no
   command approval; the echo and transcript record keep the human
   watching. The result carries the committed list back to the model,
   so a delta update is confirmed without waiting for the next pinned
   request. */
static int
handle_task_state (ToolCall *call, const char *scope_root, char *steer)
{
  char error[MAX_LINE];
  char result[MAX_TASK_RENDER + MAX_LINE];
  const char *body;

  (void) scope_root;
  (void) steer;
  if (tasks_apply (call->task_args, error, sizeof (error)) < 0)
    {
      /* The error text names ids and rules, never model text, so it
         needs no display escape. */
      print_formatted ("Error: %s\n", error);
      if (toolcall_append_result (call, error) < 0)
        return -1;
      return 0;
    }
  if (!tasks_active ())
    return toolcall_append_result (call, "Task state cleared.") < 0 ? -1 : 0;
  body = tasks_render_body ();
  snprintf (result, sizeof (result), "Task state updated; the pinned list now reads:\n%s", body != NULL ? body : "");
  return toolcall_append_result (call, result) < 0 ? -1 : 0;
}

/* Echo the patch text so the human can review the exact hunks before
   deciding; print_formatted handles the pager-style flow control and
   print_data_line keeps control bytes from reprogramming the terminal. */
static void
print_patch_text (const char *patch)
{
  const char *line = patch;

  while (*line != 0)
    {
      const char *end = strchr (line, '\n');
      size_t length = end != NULL ? (size_t) (end - line) : strlen (line);

      print_data_line (line, length);
      if (end == NULL)
        break;
      line = end + 1;
    }
}

/* One handler per tool kind: each answers a single call and returns 0
   (the loop moves on to the next call) or -1 (the round aborts). `steer`
   points into the loop's MAX_COMMAND-byte steering buffer, so the
   decision prompts, the gated tools, and the post-execution steering
   all share one capacity by construction; the read-only tools mark it
   unused. The capture buffer below hoists the loop's old
   function-static under its own name: command, job, and task tails
   write here because 64 KiB does not fit on the stack, and nothing
   persists between calls beyond each user's own bounded copy. */
typedef int (*ToolHandler) (ToolCall *call, const char *scope_root, char *steer);

static char output[CAPTURE_SIZE + 1];

static int
handle_read_file (ToolCall *call, const char *scope_root, char *steer)
{
  ToolResult tool;
  (void) steer;

  print_labeled_data ("\n[AI reads file]: ", call->path);
  if (tool_read_file (scope_root, call->path, call->offset, call->limit, &tool) < 0
      || tool.failed)
    {
      print_data_line (tool.status, strlen (tool.status));
      if (toolcall_append_result (call, tool.status) < 0)
        return -1;
      return 0;
    }
  /* The human watches the same numbered lines the model receives,
     written like live command output — control bytes visible as
     \xNN, so nothing is concealed and file bytes cannot reprogram
     the terminal. */
  write_sanitized (tool.body, tool.body_length);
  /* The read succeeded, so it joins the pinned ledger before the reply
     lands: a compaction triggered while appending the reply cannot then
     drop the fact that this file was read. */
  msg_note_read (call->path, call->offset, call->limit, 0);
  if (append_bounded_output (call, tool.status, tool.body, tool.body_length, 0) < 0)
    return -1;
  return 0;
}

static int
handle_list_dir (ToolCall *call, const char *scope_root, char *steer)
{
  ToolResult tool;
  (void) steer;

  print_labeled_data ("\n[AI lists dir]: ", call->path);
  if (tool_list_dir (scope_root, call->path, &tool) < 0 || tool.failed)
    {
      print_data_line (tool.status, strlen (tool.status));
      if (toolcall_append_result (call, tool.status) < 0)
        return -1;
      return 0;
    }
  write_sanitized (tool.body, tool.body_length);
  /* Listings join the ledger like reads: a compacted model re-lists
     directories it already listed just as readily as it re-reads files. */
  msg_note_read (call->path, call->offset, call->limit, 1);
  if (append_bounded_output (call, tool.status, tool.body, tool.body_length, 0) < 0)
    return -1;
  return 0;
}

static int
handle_apply_patch (ToolCall *call, const char *scope_root, char *steer)
{
  int execute = 0;
  char result[MAX_LINE];
  ToolResult tool;

  char offender[PATH_MAX];

  print_formatted ("\n[AI requests patch]\n");
  print_patch_text (call->patch);
  {
    char codex_offender[PATH_MAX];

    if (tool_patch_codex_markers (call->patch, codex_offender, sizeof (codex_offender)) == 1)
      {
        char safe[PATH_MAX];
        char message[PATH_MAX + 320];

        sanitize_data_text (safe, sizeof (safe), codex_offender, strlen (codex_offender));
        print_formatted ("Patch rejected: the Codex envelope (\"%s\") is not accepted here; "
                         "resend as SEARCH/REPLACE blocks: a path line relative to the "
                         "workspace root, '<<<<<<< SEARCH', the exact current lines, '=======', "
                         "the replacement lines, '>>>>>>> REPLACE'.\n",
                         safe);
        snprintf (message, sizeof (message),
                  "Error: the patch uses the Codex patch format (\"%s\"); this tool applies "
                  "SEARCH/REPLACE blocks only: a path line relative to the workspace root, "
                  "'<<<<<<< SEARCH', the exact current lines, '=======', the replacement lines, "
                  "'>>>>>>> REPLACE'. Resend the change in that form.",
                  safe);
        if (toolcall_append_result (call, message) < 0)
          return -1;
        return 0;
      }
  }
  if (tool_patch_confined (scope_root, call->patch, offender, sizeof (offender)) < 0)
    {
      char safe[PATH_MAX];
      char message[PATH_MAX + 128];

      sanitize_data_text (safe, sizeof (safe), offender, strlen (offender));
      print_formatted ("Patch blocked: %s resolves outside the workspace scope %s.\n", safe, scope_root);
      snprintf (message, sizeof (message), "Error: %s resolves outside the workspace scope %s.",
                safe, scope_root);
      if (toolcall_append_result (call, message) < 0)
        return -1;
      return 0;
    }
  if (steer[0] != 0)
    execute = 0;
  else if (full_access)
    execute = 1;
  else if (run_patch_decision (&execute, steer, MAX_COMMAND) < 0)
    return -1;
  if (execute)
    {
      if (tool_apply_patch (scope_root, call->patch, &tool) < 0 || tool.failed)
        {
          print_data_line (tool.status, strlen (tool.status));
          if (toolcall_append_result (call, tool.status) < 0)
            return -1;
          if (run_post_execution_steer (steer, MAX_COMMAND) < 0)
            return -1;
          return 0;
        }
      patches_applied++;
      print_data_line (tool.status, strlen (tool.status));
      if (toolcall_append_result (call, tool.status) < 0)
        return -1;
      if (run_post_execution_steer (steer, MAX_COMMAND) < 0)
        return -1;
    }
  else
    {
      snprintf (result, sizeof (result), "%s",
                steer[0] != 0 ? "Patch skipped because the human supplied a new direction."
                              : "Patch refused by the human.");
      if (toolcall_append_result (call, result) < 0)
        return -1;
    }
  return 0;
}

static int
handle_start_job (ToolCall *call, const char *scope_root, char *steer)
{
  int execute = 0;
  char result[MAX_LINE];

  int job_id = 0;

  print_labeled_data ("\n[AI starts job]: ", call->command);
  if (cli_no_shell ())
    {
      if (toolcall_append_result (call, "Error: background jobs are disabled by --no-shell.") < 0)
        return -1;
      return 0;
    }
  /* Same rule as the terminal tool: a backgrounded commit is still a
     commit, and full access does not waive the human's history. */
  if (cli_no_vcs () && run_git_history_command (call->command))
    {
      if (toolcall_append_result (call,
                              "Error: git commit, git tag, and git push are disabled by --no-vcs; "
                              "leave history to the operator.")
          < 0)
        return -1;
      return 0;
    }
  if (run_validate_workspace_command (call->command) < 0)
    {
      if (toolcall_append_result (call, "Error: command references a path outside the workspace scope.")
          < 0)
        return -1;
      return 0;
    }
  if (steer[0] != 0)
    execute = 0;
  else if (full_access)
    execute = 1;
  else if (run_command_decision (call, &execute, steer, MAX_COMMAND) < 0)
    return -1;
  if (execute)
    {
      int spawned = job_spawn (call->command, &job_id, scope_root,
                               cli_workspace_directory () != NULL && !full_access && !run_shell_direct ()
                                   && landlock_enabled,
                               session_name ());

      if (spawned < 0)
        {
          snprintf (result, sizeof (result), "%s", spawned == -2
                      ? "Error: too many jobs are running; stop one with stop_job before starting another."
                      : "Execution error: cannot start the job.");
          if (toolcall_append_result (call, result) < 0)
            return -1;
          return 0;
        }
      print_formatted ("[job %d started] log: %s\n", job_id, job_by_id (job_id)->log_path);
      print_jobs_status ();
      snprintf (result, sizeof (result),
                "[job %d started] Output appends to the job log; it is exempt from the command timeout. "
                "Poll with job_status %d and stop it with stop_job %d when done.",
                job_id, job_id, job_id);
      if (toolcall_append_result (call, result) < 0)
        return -1;
      if (run_post_execution_steer (steer, MAX_COMMAND) < 0)
        return -1;
    }
  else
    {
      snprintf (result, sizeof (result), "%s",
                steer[0] != 0 ? "Job skipped because the human supplied a new direction."
                              : "Job refused by the human.");
      if (toolcall_append_result (call, result) < 0)
        return -1;
    }
  return 0;
}

static int
handle_job_status (ToolCall *call, const char *scope_root, char *steer)
{
  char result[MAX_LINE];
  size_t output_length = 0;
  size_t dropped_length = 0;
  (void) scope_root;
  (void) steer;

  reap_jobs ();
  if (call->job_id == 0)
    {
      char listing[MAX_JOBS * 720 + 64];

      if (jobs_list (listing, sizeof (listing)) == 0)
        {
          print_formatted ("[job status] no jobs\n");
          if (toolcall_append_result (call, "No jobs have been started.") < 0)
            return -1;
          return 0;
        }
      if (toolcall_append_result (call, listing) < 0)
        return -1;
      return 0;
    }
  {
    Job *job = job_by_id (call->job_id);

    if (job == NULL)
      {
        snprintf (result, sizeof (result), "Error: no job with id %d; job_status without id lists them.",
                  call->job_id);
        print_formatted ("%s\n", result);
        if (toolcall_append_result (call, result) < 0)
          return -1;
        return 0;
      }
    {
      long elapsed = (long)(time (NULL) - job->started);
      const char *state = job_state_name (job);
      char label[48];

      snprintf (label, sizeof (label), "[job %d] %s: ", job->id, state);
      print_labeled_data (label, job->command);
      if (job->state == JOB_RUNNING)
        snprintf (result, sizeof (result), "job %d: running, %lds elapsed. Log tail:", job->id, elapsed);
      else if (job->state == JOB_PAUSED)
        snprintf (result, sizeof (result),
                  "job %d: paused by a job-control signal, %lds elapsed, pid %d. "
                  "Resume with kill -CONT %d, or stop_job %d ends it. Log tail:",
                  job->id, elapsed, job->pid, job->pid, job->id);
      else
        snprintf (result, sizeof (result), "job %d: %s after %lds, exit status %d. Log tail:", job->id, state,
                  (long)(job->finished - job->started), job->exit_status);
      output_length = read_log_tail (job->log_path, output, CAPTURE_SIZE, &dropped_length);
      /* The human watches the same log tail the model receives,
         written like live command output, control bytes visible,
         so nothing is concealed. write_sanitized tracks the
         partial line or later notices would glue to it. Under /quiet
         the tail stays off screen: outcome and totals stay, the
         bulk does not. */
      if (print_quiet ())
        {
          char state[64];

          if (job->state == JOB_RUNNING)
            snprintf (state, sizeof (state), "still running");
          else if (job->state == JOB_PAUSED)
            snprintf (state, sizeof (state), "paused");
          else
            snprintf (state, sizeof (state), "exit status %d", job->exit_status);
          print_folded_output (dropped_length + output_length, state);
        }
      else
        write_sanitized (output, output_length);
      print_line_break ();
      if (append_bounded_output (call, result, output, output_length, dropped_length) < 0)
        return -1;
    }
  }
  return 0;
}

static int
handle_stop_job (ToolCall *call, const char *scope_root, char *steer)
{
  int execute = 0;
  char result[MAX_LINE];
  size_t output_length = 0;
  size_t dropped_length = 0;
  (void) scope_root;

  Job *job;

  print_formatted ("\n[AI stops job]: %d\n", call->job_id);
  if (cli_no_shell ())
    {
      if (toolcall_append_result (call, "Error: background jobs are disabled by --no-shell.") < 0)
        return -1;
      return 0;
    }
  if (steer[0] != 0)
    execute = 0;
  else if (full_access)
    execute = 1;
  else if (run_stop_decision (&execute, steer, MAX_COMMAND) < 0)
    return -1;
  if (!execute)
    {
      snprintf (result, sizeof (result), "%s",
                steer[0] != 0 ? "Stop skipped because the human supplied a new direction."
                              : "Stop refused by the human.");
      if (toolcall_append_result (call, result) < 0)
        return -1;
      return 0;
    }
  reap_jobs ();
  job = job_by_id (call->job_id);
  if (job == NULL)
    {
      snprintf (result, sizeof (result), "Error: no job with id %d; job_status without id lists them.",
                call->job_id);
      print_formatted ("%s\n", result);
      if (toolcall_append_result (call, result) < 0)
        return -1;
      return 0;
    }
  if (job->state == JOB_RUNNING || job->state == JOB_PAUSED)
    {
      job_terminate (job);
      print_formatted ("[job %d stopped] status %d\n", job->id, job->exit_status);
      print_jobs_status ();
      snprintf (result, sizeof (result), "[job %d stopped] exit status %d. Log tail:", job->id,
                job->exit_status);
    }
  else
    snprintf (result, sizeof (result), "[job %d already %s] exit status %d. Log tail:", job->id,
              job_state_name (job), job->exit_status);
  output_length = read_log_tail (job->log_path, output, CAPTURE_SIZE, &dropped_length);
  if (print_quiet ())
    {
      char state[64];

      snprintf (state, sizeof (state), "exit status %d", job->exit_status);
      print_folded_output (dropped_length + output_length, state);
    }
  else
    write_sanitized (output, output_length);
  print_line_break ();
  if (append_bounded_output (call, result, output, output_length, dropped_length) < 0)
    return -1;
  if (run_post_execution_steer (steer, MAX_COMMAND) < 0)
    return -1;
  return 0;
}

/* Collect the fanned-out subagents: every settled slot hands its result
   to the call that spawned it, in spawn order, so the conversation reads
   the results in the order the model asked for them. One drain offers
   the human the post-execution steering a sequential delegation offered
   after each run. */
static int
drain_task_slots (char *steer)
{
  int drained = 0;

  while (run_task_pending () > 0)
    {
      ToolCall *call = NULL;
      const char *transcript = NULL;
      size_t output_length = 0;
      size_t dropped_length = 0;
      int status = 0;
      int timed_out = 0;
      char result[MAX_LINE];
      /* Just "\nTranscript: " plus one MAX_PATH path, so the combined
         result provably fits MAX_LINE. */
      char transcript_note[MAX_PATH + 16];

      if (run_task_wait (&call, output, CAPTURE_SIZE, &output_length, &dropped_length, &status,
                         &timed_out, &transcript)
          != 1)
        break;
      /* A reserved transcript is the pointer that keeps the delegation's
         full run findable after this bounded output tail. */
      transcript_note[0] = 0;
      if (transcript != NULL)
        snprintf (transcript_note, sizeof (transcript_note), "\nTranscript: %s", transcript);
      if (timed_out)
        snprintf (result, sizeof (result), "Subagent timed out after %d seconds.%s\nOutput tail:",
                  command_timeout, transcript_note);
      else
        snprintf (result, sizeof (result), "Subagent finished, exit status %d.%s\nOutput tail:",
                  status, transcript_note);
      if (append_bounded_output (call, result, output, output_length, dropped_length) < 0)
        return -1;
      drained++;
    }
  if (drained > 0 && run_post_execution_steer (steer, MAX_COMMAND) < 0)
    return -1;
  return 0;
}

static int
handle_task (ToolCall *call, const char *scope_root, char *steer)
{
  int execute = 0;
  (void) scope_root;

  print_formatted ("\n[AI delegates task]:\n");
  print_data_line (call->command, strlen (call->command));
  if (subagent_depth)
    {
      if (toolcall_append_result (call,
                              "Error: delegation is disabled inside subagents; handle the subtask yourself.")
          < 0)
        return -1;
      return 0;
    }
  /* Terminal mode needs no gate here: the child's own command
     approvals reach the human through /dev/tty. Under the TUI they
     cannot, so an `a` runs the child --no-shell and only `f` (or
     prior full access) grants it commands without approval. */
  if (steer[0] != 0)
    execute = 0;
  else if (full_access)
    execute = 1;
  else if (run_command_decision (call, &execute, steer, MAX_COMMAND) < 0)
    return -1;
  if (execute && run_task_slots_free () == 0)
    {
      /* The table is bounded but a delegation is never refused: a full
         table drains here and this call takes the freed slot, so a big
         fan-out runs in batches instead of failing. */
      if (drain_task_slots (steer) < 0)
        return -1;
      if (steer[0] != 0)
        execute = 0;
    }
  if (execute)
    {
      if (run_task_spawn (call, call->command) < 0)
        {
          if (toolcall_append_result (call,
                                  "Error: cannot start the subagent; fork or /proc/self/exe failed.")
              < 0)
            return -1;
          return 0;
        }
      /* The result joins the conversation when the table drains at the
         end of this tool round. */
    }
  else
    {
      char result[MAX_LINE];

      snprintf (result, sizeof (result), "%s",
                steer[0] != 0 ? "Task skipped because the human supplied a new direction."
                              : "Task refused by the human.");
      if (toolcall_append_result (call, result) < 0)
        return -1;
    }
  return 0;
}

/* Read-shaped terminal commands join the ledger through the side door
   the model actually uses: exploration runs through rg/grep/sed/cat at
   least as readily as through read_file, and a compaction used to cost
   those reads just the same. Each &&/;/|-chained segment whose first
   word is a reader notes the workspace files it names - flags, patterns,
   and programs fall to the stat() check - recording the path and the
   segment, never the output. */
static void
note_command_reads (const char *command, const char *scope_root)
{
  static const char *const readers[] = { "sed", "grep", "cat", "head", "tail", "awk", "rg", NULL };
  /* Command text can reach MAX_COMMAND; the scanner only needs enough
     to find the reader word and its paths, and the ledger truncates the
     segment anyway, so a bounded copy keeps the frame small. */
  char text[1024];
  char *segment;
  char *segments;

  snprintf (text, sizeof (text), "%.1000s", command);
  for (segment = strtok_r (text, "&;|", &segments); segment != NULL;
       segment = strtok_r (NULL, "&;|", &segments))
    {
      char label[256];
      char *word;
      char *words;
      const char *base;
      size_t index;

      while (*segment == ' ' || *segment == '\t')
        segment++;
      /* The scan below splits the segment in place, so the pristine
         text is copied first; it is what the ledger entry shows. */
      snprintf (label, sizeof (label), "%.200s", segment);
      word = strtok_r (segment, " \t", &words);
      if (word == NULL)
        continue;
      base = strrchr (word, '/');
      base = base != NULL ? base + 1 : word;
      for (index = 0; readers[index] != NULL && strcmp (base, readers[index]) != 0; index++)
        ;
      if (readers[index] == NULL)
        continue;
      while ((word = strtok_r (NULL, " \t", &words)) != NULL)
        {
          size_t length = strlen (word);
          const char *relative;
          char full[PATH_MAX];
          struct stat info;

          if (word[0] == '-' || length >= MAX_PATH)
            continue;
          /* A sed range often arrives quoted; one surrounding pair is
             stripped so a quoted path still resolves. */
          if (length >= 2 && (word[0] == '\'' || word[0] == '"') && word[length - 1] == word[0])
            {
              word[length - 1] = 0;
              word++;
              length -= 2;
            }
          if (length == 0)
            continue;
          relative = word;
          if (word[0] == '/')
            {
              size_t root_length = strlen (scope_root);

              if (strncmp (word, scope_root, root_length) != 0 || word[root_length] != '/')
                continue;
              relative = word + root_length + 1;
              snprintf (full, sizeof (full), "%s", word);
            }
          else
            {
              while (relative[0] == '.' && relative[1] == '/')
                relative += 2;
              if (relative[0] == 0)
                continue;
              snprintf (full, sizeof (full), "%s/%s", scope_root, relative);
            }
          if (stat (full, &info) == 0 && S_ISREG (info.st_mode))
            msg_note_cmd_read (relative, label);
        }
    }
}

static int
handle_terminal (ToolCall *call, const char *scope_root, char *steer)
{
  int execute = 0;
  int status;
  int timed_out = 0;
  size_t output_length = 0;
  size_t dropped_length = 0;
  char result[MAX_LINE];

  print_labeled_data ("\n[AI requests command]: ", call->command);
  if (cli_no_shell ())
    {
      if (toolcall_append_result (call,
                              "Error: the terminal tool is disabled by --no-shell; use read_file, list_dir, "
                              "search_replace, or task_state.")
          < 0)
        return -1;
      return 0;
    }
  /* Ahead of the approval branch on purpose: force mode answers "the
     machine may act", while this guard encodes "the human still owns
     history" — full access must not slip a commit through. */
  if (cli_no_vcs () && run_git_history_command (call->command))
    {
      if (toolcall_append_result (call,
                              "Error: git commit, git tag, and git push are disabled by --no-vcs; "
                              "leave history to the operator.")
          < 0)
        return -1;
      return 0;
    }
  if (run_validate_workspace_command (call->command) < 0)
    {
      if (toolcall_append_result (call, "Error: command references a path outside the workspace scope.")
          < 0)
        return -1;
      return 0;
    }
  if (steer[0] != 0)
    execute = 0;
  else if (full_access)
    execute = 1;
  else if (run_command_decision (call, &execute, steer, MAX_COMMAND) < 0)
    return -1;
  if (execute)
    {
      if (run_command (call->command, output, CAPTURE_SIZE, &output_length, &dropped_length, &status,
                       &timed_out)
          < 0)
        {
          snprintf (result, sizeof (result), "Execution error: %s", strerror (errno));
          if (toolcall_append_result (call, result) < 0)
            return -1;
          return 0;
        }
      if (timed_out)
        snprintf (result, sizeof (result), "[command timed out after %d seconds] exit status %d. Output:",
                  command_timeout, status);
      else
        {
          snprintf (result, sizeof (result), "[command completed] exit status %d. Output:", status);
          /* Reads through the command join the ledger before the reply
             lands, exactly like the file tools: a compaction triggered
             by the reply cannot drop the fact of the read. */
          note_command_reads (call->command, scope_root);
        }
      if (append_bounded_output (call, result, output, output_length, dropped_length) < 0)
        return -1;
      if (run_post_execution_steer (steer, MAX_COMMAND) < 0)
        return -1;
    }
  else
    {
      snprintf (result, sizeof (result), "%s",
                steer[0] != 0 ? "Execution skipped because the human supplied a new direction."
                              : "Execution refused by the human.");
      if (toolcall_append_result (call, result) < 0)
        return -1;
    }
  return 0;
}

/* A plugin tool call runs the plugin's Lisp function over the raw
   argument JSON and returns the handler's value as the tool result: a
   tool call is model-initiated, so its result is its only channel and
   nothing is steered here. The hosts the handler calls gate themselves
   exactly as in a /command handler, and a failure rides back to the
   model as the tool result so the round continues. */
static int
handle_lisp_tool (ToolCall *call, const char *scope_root, char *steer)
{
  char result[MAX_COMMAND];

  (void) scope_root;
  (void) steer;
  /* The label line every other tool prints: without it a plugin handler
     runs invisibly, and an approval prompt it raises through ai-run
     would appear with no tool context around it. */
  print_labeled_data ("\n[AI runs lisp tool]: ", call->name);
  lisp_run_tool (call->name, call->tool_args, result, sizeof (result));
  if (toolcall_append_result (call, result) < 0)
    return -1;
  return 0;
}

/* A memory call applies its raw arguments directly: the module validates
   the schema and enforces the caps, its note becomes the tool result, and
   the marker echoes to the thoughts pane. Nothing is steered because a
   durable fact is workspace state, not a host side effect. */
static int
handle_memory (ToolCall *call, const char *scope_root, char *steer)
{
  char result[MAX_COMMAND];

  (void) scope_root;
  (void) steer;
  print_labeled_data ("\n[AI memory tool]: ", call->name);
  memory_apply (call->task_args, result, sizeof (result));
  print_formatted ("[memory] %s\n", result);
  if (toolcall_append_result (call, result) < 0)
    return -1;
  return 0;
}

/* The sanctioned mid-run question channel. The question prints with the
   label every tool gets, and the answer arrives through the interactive
   reader the approval prompts share — a terminal, the TUI's stdin pipe,
   or /dev/tty behind a supervised one-shot — then rides back as the
   tool result so the round continues with the missing information. The
   read blocks without a timeout by design: the human is the brake, and
   a run that wants no questions starts --no-ask. Nobody reachable fails
   soft — a question no one can answer must not kill the run the way a
   refused approval aborts it — and a subagent or an ask-disabled run
   gets a refusal, since neither has a human on this channel. */
static int
handle_ask_user (ToolCall *call, const char *scope_root, char *steer)
{
  char answer[MAX_COMMAND];

  (void) scope_root;
  (void) steer;
  print_labeled_data ("\n[AI asks]: ", call->question);
  if (subagent_depth || !ask_user_enabled || cli_no_ask ())
    {
      if (toolcall_append_result (call,
                                  "Error: no human is reachable on this channel (ask_user is "
                                  "disabled for this run, or this is a subagent). Proceed with "
                                  "your best judgment and report what you could not determine "
                                  "in your final answer.") < 0)
        return -1;
      return 0;
    }
  if (steering_read_interactive_line ("[answer]: ", answer, sizeof (answer)) < 0)
    {
      if (toolcall_append_result (call,
                                  "Error: no human is reachable: no terminal is attached to "
                                  "this run. Proceed with your best judgment and report what "
                                  "you could not determine.") < 0)
        return -1;
      return 0;
    }
  if (answer[0] == 0)
    strcpy (answer, "(The human submitted an empty answer and provided no information.)");
  print_formatted ("[ask] %s\n", answer);
  if (toolcall_append_result (call, answer) < 0)
    return -1;
  return 0;
}

static const struct
{
  ToolKind kind;
  ToolHandler handler;
} tool_handlers[] =
{
  {TOOL_TERMINAL, handle_terminal},
  {TOOL_TASK_STATE, handle_task_state},
  {TOOL_READ_FILE, handle_read_file},
  {TOOL_LIST_DIR, handle_list_dir},
  {TOOL_APPLY_PATCH, handle_apply_patch},
  {TOOL_START_JOB, handle_start_job},
  {TOOL_JOB_STATUS, handle_job_status},
  {TOOL_STOP_JOB, handle_stop_job},
  {TOOL_TASK, handle_task},
  {TOOL_LISP, handle_lisp_tool},
  {TOOL_MEMORY, handle_memory},
  {TOOL_ASK_USER, handle_ask_user},
};

static int
process_tool_calls (ToolCall *calls, size_t call_count)
{
  char steer[MAX_COMMAND];
  const char *scope_root = cli_workspace_directory () != NULL ? workspace_root : current_directory;
  size_t index;

  steer[0] = 0;
  reap_jobs ();
  for (index = 0; index < call_count; index++)
    {
      ToolCall *call = &calls[index];
      ToolHandler handler = NULL;
      size_t entry;

      if (call->valid && call->supported)
        for (entry = 0; entry < nelem (tool_handlers); entry++)
          if (tool_handlers[entry].kind == call->kind)
            {
              handler = tool_handlers[entry].handler;
              break;
            }
      if (handler != NULL)
        {
          if (handler (call, scope_root, steer) < 0)
            {
              /* Quit or fatal error: no spawned subagent may outlive
                 the round that died here. */
              run_task_cancel ();
              return -1;
            }
          continue;
        }
      if (call->overflow)
        {
          char message[MAX_NAME + 320];

          /* The transport could not deliver this call's arguments whole:
             report the tool, the bound, and the recovery, then keep going
             so the sibling calls and the next round still happen. */
          snprintf (message, sizeof (message),
                    "Error: the %s call exceeded the %d byte streamed-argument limit and its arguments "
                    "were discarded, so nothing ran. Land the change as smaller patches, one file per "
                    "search_replace call, and read only the range you need.",
                    call->name, (int) MAX_STREAM_ARGUMENTS);
          print_formatted ("%s\n", message);
          if (toolcall_append_result (call, message) < 0)
            return -1;
          continue;
        }
      if (!call->valid)
        {
          print_formatted ("Error: malformed or missing tool arguments.\n");
          if (toolcall_append_result (call, "Error: malformed or missing tool arguments.") < 0)
            return -1;
        }
      else
        {
          if (toolcall_append_result (call,
                                      "Error: unsupported tool; use run_terminal_command, read_file, list_dir, "
                                      "search_replace, task_state, task, start_job, job_status, stop_job, "
                                      "ask_user, or a plugin tool.")
              < 0)
            return -1;
        }
    }
  /* Fan-out settles before the next AI request: every spawned subagent
     hands its result to the call that made it, so no child outlives the
     round. */
  if (run_task_pending () > 0 && drain_task_slots (steer) < 0)
    return -1;
  if (steering_append (steer, sizeof (steer)) < 0)
    return -1;
  if (steer[0] != 0)
    {
      char user_message[MAX_COMMAND + 64];

      snprintf (user_message, sizeof (user_message), "HUMAN STEERING DURING TOOL EXECUTION: %s", steer);
      if (msg_add_text ("user", user_message, 0) < 0)
        return -1;
    }
  return 0;
}

static int
add_pending_request_steering (void)
{
  char steering[MAX_COMMAND];

  if (!steering_available ())
    return 0;
  steering[0] = 0;
  if (steering_append (steering, sizeof (steering)) < 0)
    return -1;
  if (steering[0] == 0)
    return 0;
  {
    char user_message[MAX_COMMAND + 64];

    snprintf (user_message, sizeof (user_message), "HUMAN STEERING DURING AI REQUEST: %s", steering);
    return msg_add_text ("user", user_message, 0);
  }
}

/* Reasoning models re-think from scratch every round (prior reasoning is
   never stored), so a complex task can drift into endless information
   collection until the hard round limit cuts the model off mid-stride
   with no answer at all. Two advisory user messages in the harness's
   voice, like the steering notices, ask it to land instead: once when a
   turn crosses AI_WRAPUP_ROUNDS, and once on the last round before the
   stop — a tool call there is wasted, because its result arrives after
   the model's last chance to read it. The soft notice appends a stall
   clause when no patch has landed yet: endless reading is the exact
   drift this guard exists for, and naming the missing edits moves the
   model where the generic budget warning did not. */
static int
add_wrapup_notice (int round)
{
  char message[MAX_LINE];

  if (round == max_tool_rounds - 1)
    {
      snprintf (message, sizeof (message),
                "SYSTEM NOTICE: this is your last response before the %d-round limit stops the "
                "conversation. Do not call tools now: their results arrive after your last chance "
                "to read them. Give your final answer in this response.",
                max_tool_rounds);
      print_formatted ("[final-round notice sent]\n");
    }
  else
    {
      /* A session with no landed patch is stalling, not wrapping up.
         The clause stays advisory: a genuinely read-only task reads it
         and carries on. */
      const char *stall = patches_applied == 0
                              ? " You have not applied a patch yet: if this task calls for "
                                "changes, land the first one now."
                              : "";

      snprintf (message, sizeof (message),
                "SYSTEM NOTICE: you have already used %d tool rounds on this task. Stop collecting "
                "more information unless a step is genuinely unfinished, and give your final answer "
                "from what you already have.%s",
                round, stall);
      print_formatted ("[wrap-up notice sent after %d tool rounds]%s\n", round,
                       patches_applied == 0 ? " (no patch applied yet)" : "");
    }
  return msg_add_text ("user", message, 0);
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
  if (process_tool_calls (calls, call_count) < 0)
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
static void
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
  if (cli_workspace_directory () != NULL && !full_access)
    {
      if (!landlock_enabled)
        print_formatted ("Sandbox: lexical path filter (landlock disabled)\n");
      else if (landlock_supported () > 0)
        print_formatted ("Sandbox: landlock rules + lexical path filter\n");
      else
        print_formatted ("Sandbox: lexical path filter (landlock unavailable on this kernel)\n");
    }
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
    print_formatted ("Command output folds on screen (--quiet); /quiet shows it in full.\n");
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
     visible proof a supervised run passed --no-vcs. */
  print_formatted (cli_no_vcs ()
                      ? "ai %s %s %s one-shot; Model: %s; Endpoint: http://%s:%d%s; git history guarded (--no-vcs)\n"
                      : "ai %s %s %s one-shot; Model: %s; Endpoint: http://%s:%d%s\n",
                   VERSION, BUILD_DATE, BUILD_REVISION, model, transport_api_host (),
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

int
ai_main (int argc, char **argv)
{
  static char response_storage[MAX_RESPONSE];
  static char prompt[MAX_INITIAL_PROMPT];
  const char *response_start = NULL;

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
  one_shot = cli_exec_prompt () != NULL;
  if (one_shot && build_one_shot_prompt (prompt, sizeof (prompt)) < 0)
    return 1;
  setup_runtime ();
  if (!one_shot)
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
          /* The human's verdict on the agent's own channel, with the
             strongest possible human intent behind it: no approval gate,
             the run.c:803 principle for `!` commands. The engine owns the
             mechanics and the honest refusals; this handler owns the two
             audiences — the report for the terminal, and a user message
             for the model, so the next round re-reads the reverted files
             instead of colliding with the stale context it still holds.
             One-shot runs never reach a [You] prompt, so they never see
             this command. */
          const char *argument = prompt[5] == 0 ? "" : prompt + 6;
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
                      continue;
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
             TUI: AI command output folds on screen — command lines and
             exit statuses stay — so the scroll stays a conversation. The
             fold is display-only (the model still gets its full bounded
             tail), and ! commands the human typed never fold. */
          print_set_quiet (!print_quiet ());
          print_formatted (print_quiet () ? "[quiet mode is now ON; command output folds on screen]\n"
                                          : "[quiet mode is now OFF; command output streams in full]\n");
          continue;
        }
      if (!one_shot && strcmp (prompt, "/ask") == 0)
        {
          /* The live half of --no-ask: the request builder consults the
             gate at schema assembly, so the next round carries (or drops)
             the tool and the model only ever plans around a channel that
             answers. --no-ask stays the hard off switch for the run —
             the answer read blocks with no timeout, so a start that asked
             for no questions cannot re-arm itself from the prompt — while
             /ask owns every other transition, re-enabling being the
             useful direction: the default is on. */
          if (cli_no_ask ())
            print_formatted ("[ask mode is locked OFF by --no-ask for this run]\n");
          else
            {
              ask_user_enabled = !ask_user_enabled;
              print_formatted (ask_user_enabled
                                 ? "[ask mode is now ON; the model may ask you questions]\n"
                                 : "[ask mode is now OFF; the model no longer has the ask_user tool]\n");
            }
          continue;
        }
      if (!one_shot && strcmp (prompt, "/refresh") == 0)
        {
          /* The tty startup heal, on demand: a program run after this one
             can leave the DEC graphics charset selected, and every later
             line renders as line drawing. G0 back to ASCII and selected
             restores the terminal without restarting the session. Without
             a terminal on stdout — the TUI pipe, a redirect — there is
             nothing to heal, and control bytes never go into a pipe. */
          if (!ui_mode && isatty (STDOUT_FILENO))
            {
              write_all (STDOUT_FILENO, "\033(B\017", 4);
              print_formatted ("[terminal state restored]\n");
            }
          else
            print_formatted ("[refresh] nothing to restore: stdout is not a terminal\n");
          continue;
        }
      if (!one_shot && strcmp (prompt, "/skills") == 0)
        {
          int index;

          if (skill_count () == 0)
            print_formatted ("No skills found under " SKILLS_DIR " or ~/.ai/skills.\n");
          for (index = 0; index < skill_count (); index++)
            print_formatted ("%s: %s\n", skill_at (index)->name, skill_at (index)->description);
          continue;
        }
      if (!one_shot && strcmp (prompt, "/plugins") == 0)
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
          const char *listing = memory_listing ();

          if (listing[0] == 0)
            print_formatted ("No memory saved for this workspace yet.\n");
          else
            print_formatted ("Saved memory, read-only, one fact per line:\n%s", listing);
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
          size_t start = 0;
          size_t end;

          /* Fold the older half of the conversation, between subtasks:
             system messages stay, groups stay whole, and enough recent
             context remains that the next request still has a user turn. */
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
          continue;
        }
      if (!one_shot && strncmp (prompt, "/model", 6) == 0 && (prompt[6] == 0 || prompt[6] == ' '))
        {
          char *name = prompt + 6;
          size_t name_length;

          /* Bare /model reports; a name switches from the next request on.
             The conversation keeps its history: only the request header
             changes, so a mid-session model swap costs no context. */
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
              print_formatted ("[model is now %s]\n", model);
            }
          continue;
        }
      if (!one_shot && strcmp (prompt, "/help") == 0)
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
                           "/skills         list skills\n"
                           "/skill <name>   load a skill\n"
                           "/memory         list saved memories\n"
                           "/plugins        list Lisp-defined commands and tools\n"
                           "/file <path>    attach a text file to the next prompt\n"
                           "@ <path>        same as /file\n"
                           "! <command>     run shell command\n"
                           "/exit, /quit    exit\n");
          continue;
        }
      /* /export renders the live store, so it works without a saved
         session too; an explicit path beats the default beside the
         transcript. */
      if (!one_shot && strncmp (prompt, "/export", 7) == 0
          && (prompt[7] == 0 || prompt[7] == ' ' || prompt[7] == '\t'))
        {
          char argument[MAX_PATH];
          const char *cursor;
          size_t length;

          cursor = prompt + 7;
          while (*cursor == ' ' || *cursor == '\t')
            cursor++;
          length = strlen (cursor);
          if (length >= sizeof (argument))
            {
              print_formatted ("[export] path is too long\n");
              continue;
            }
          memcpy (argument, cursor, length + 1);
          while (length > 0
                 && (argument[length - 1] == ' '
                     || argument[length - 1] == '\t'))
            argument[--length] = 0;
          export_conversation (length > 0 ? argument : NULL);
          continue;
        }
      /* /untrust edits the session trust list: the bare form forgets
         every trusted word, /untrust <word> forgets one entry. Words
         that were never trusted say so instead of failing silently. */
      if (!one_shot && strncmp (prompt, "/untrust", 8) == 0
          && (prompt[8] == 0 || prompt[8] == ' ' || prompt[8] == '\t'))
        {
          char untrust_word[MAX_PATH];
          const char *untrust_cursor = prompt + 8;
          size_t untrust_length;

          while (*untrust_cursor == ' ' || *untrust_cursor == '\t')
            untrust_cursor++;
          untrust_length = strlen (untrust_cursor);
          if (untrust_length >= sizeof (untrust_word))
            {
              print_formatted ("[trust] word is too long\n");
              continue;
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
      response_start = NULL;
      reap_jobs ();
      /* The working indicators name the round in flight: this turn's
         first request is round 1, and the limits ride along so every
         later round of the turn publishes them too. */
      round_current = 1;
      round_limit = max_tool_rounds;
      wrapup_limit = wrapup_rounds;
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
                continue;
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
          continue;
        }
      {
        int result;
        int round;
        int pending_round = 0;
        /* Each notice fires at most once per turn: a failed request that
           retries (round--) must not send a second copy. */
        int wrapup_sent = 0;
        int final_sent = 0;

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
            if (round == max_tool_rounds)
              {
                print_formatted ("\n[AI Response]: Stopped after %d tool rounds; raise AI_TOOL_ROUNDS for longer tasks.\n",
                                 max_tool_rounds);
                result = 0;
                break;
              }
            /* The final-round notice outranks the soft one when both fall
               on the same round: one message, the sharper rule. */
            if (wrapup_rounds > 0 && !final_sent && round == max_tool_rounds - 1)
              {
                final_sent = 1;
                if (add_wrapup_notice (round) < 0)
                  return 1;
              }
            else if (wrapup_rounds > 0 && !wrapup_sent && round == wrapup_rounds)
              {
                wrapup_sent = 1;
                if (add_wrapup_notice (round) < 0)
                  return 1;
              }
            response_start = NULL;
            reap_jobs ();
            /* Loop round k issues response k+1: the indicators count the
               response in flight, 1-based, so the limit's last request
               reads round_limit/round_limit and the round a retry resends
               (round-- above) republishes the same number. */
            round_current = round + 1;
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
      }
      if (one_shot)
        break;
    }
  if (!one_shot)
    {
      msg_print_usage_summary ();
      print_formatted ("\n[bye]\n");
    }
  return 0;
}
