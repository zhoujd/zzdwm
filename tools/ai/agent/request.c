/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE

#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "cli.h"
#include "def.h"
#include "lisp.h"
#include "memory.h"
#include "msg.h"
#include "skill.h"
#include "util.h"

/* Run configuration copied once at setup and live-updated on /ask
   and /model: ai.c owns the originals (environment parsing, flag
   handling, the banner) and pushes the values here through
   request_configure, so the builder never reaches back through an
   extern. The roots are ai.c arrays whose contents settle in
   enter_workspace before setup_runtime and never change afterwards;
   the pointers are copied once, not the storage. */
static char model[MAX_MODEL];
static char thinking_effort[8];
static int streaming_enabled = 1;
static int subagent_depth;
static int ask_user_enabled = 1;
static int tools_suppressed;
static const char *workspace_root = "";
static const char *current_directory = "";

void
request_configure (const char *model_value, const char *thinking_value,
                   int streaming, int subagent, int ask,
                   const char *workspace_root_value,
                   const char *current_directory_value)
{
  snprintf (model, sizeof (model), "%s", model_value);
  snprintf (thinking_effort, sizeof (thinking_effort), "%s", thinking_value);
  streaming_enabled = streaming;
  subagent_depth = subagent;
  ask_user_enabled = ask;
  workspace_root = workspace_root_value;
  current_directory = current_directory_value;
}

void
request_set_model (const char *model_value)
{
  snprintf (model, sizeof (model), "%s", model_value);
}

void
request_set_ask_enabled (int enabled)
{
  ask_user_enabled = enabled;
}

/* The wrap-up window's final request carries no tools array at all —
   the model cannot plan another round, so the turn is guaranteed to
   end in text. The ladder in ai.c raises this for that one request and
   the next turn's start clears it. */
void
request_set_tools_suppressed (int suppressed)
{
  tools_suppressed = suppressed;
}

int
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

int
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

/* The project instructions: a workspace-root AGENTS.md is pinned whole
   as a system message right after the workspace facts, one read per
   conversation start, so a fresh run and /new both re-read it and
   --continue picks up edits between runs. Instructions are content
   rather than configuration: a file past the cap is read to the cap
   with a note pointing at read_file for the rest instead of being
   refused, while a missing, empty, or unreadable file pins nothing —
   a directory without AGENTS.md behaves as before, and --no-agents
   opts the run out even when the file is there. */
#define AGENTS_FILE_BYTES (32 * 1024)

int
add_agents_message (void)
{
  /* One slot past the cap keeps the read NUL-terminated even at full
     length, and terminating after every read stops a /new re-read of a
     shrunk file from reusing the tail of the previous one. */
  static char body[AGENTS_FILE_BYTES + 1];
  const char *directory = cli_workspace_directory () != NULL ? workspace_root : current_directory;
  char content[AGENTS_FILE_BYTES + 512];
  char path[PATH_MAX + 16];
  struct stat info;
  FILE *file;
  size_t held;
  int written;

  if (cli_no_agents ())
    return 0;
  snprintf (path, sizeof (path), "%s/AGENTS.md", directory);
  if (stat (path, &info) != 0 || !S_ISREG (info.st_mode))
    return 0;
  file = fopen (path, "rb");
  if (file == NULL)
    return 0;
  held = fread (body, 1, AGENTS_FILE_BYTES, file);
  fclose (file);
  if (held == 0)
    return 0;
  body[held] = 0;
  written = snprintf (content, sizeof (content),
                      "Project instructions from AGENTS.md at the workspace root; the operator maintains "
                      "them and they apply to every task:\n\n%s",
                      body);
  if (written < 0 || (size_t) written >= sizeof (content))
    return -1;
  if (info.st_size > (off_t) AGENTS_FILE_BYTES)
    {
      const char *separator = body[held - 1] == '\n' ? "" : "\n";
      if (snprintf (content + written, sizeof (content) - written,
                    "%s[truncated at %d bytes; read_file AGENTS.md pages through the rest]\n",
                    separator, AGENTS_FILE_BYTES)
          < 0)
        return -1;
    }
  return msg_add_text ("system", content, 1);
}

/* The saved-memory listing rides as a system message right after the
   skills, so every conversation, fresh or resumed, starts knowing which
   durable facts exist and where their bodies live. */
int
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

int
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
  if (buffer_append_string (&buffer, "]") < 0)
    return -1;
  /* The tools array, suppressed only for the wrap-up window's final
     request: a model that cannot see tools cannot plan another round. */
  if (!tools_suppressed
      && buffer_append_string (&buffer, ",\"tools\":[{\"type\":\"function\",\"function\":{"
                                         "\"name\":\"read_file\",\"description\":"
                                     "\"Read one text file inside the workspace and return numbered lines. "
                                     "Cheaper and safer than cat: no shell quoting and no approval needed. "
                                     "Files read this session are pinned in the [read this session] ledger "
                                     "in every request; do not re-read one it lists. A status that reports "
                                     "a line range means the file continues past the last returned line; "
                                     "continue reading with offset. To survey several files, pass paths as "
                                     "an array of two to eight entries instead: every file is read whole, "
                                     "sections return in call order sharing the same 64 KiB budget, and "
                                     "each is headed by its own status. paths is exclusive with path, and "
                                     "offset and limit pair with the single-path form only.\","
                                     "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                     "\"path\":{\"type\":\"string\",\"description\":"
                                     "\"File path relative to the workspace, or absolute inside it.\"},"
                                     "\"paths\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},"
                                     "\"minItems\":2,\"maxItems\":8,\"description\":"
                                     "\"Two to eight file paths read whole in one reply; exclusive with "
                                     "path and with offset/limit.\"},"
                                     "\"offset\":{\"type\":\"integer\",\"description\":"
                                     "\"First line to return, 1-based; default 1.\"},"
                                     "\"limit\":{\"type\":\"integer\",\"description\":"
                                     "\"Maximum number of lines to return; default unlimited.\"}}}}},"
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
                                     "\"name\":\"grep\",\"description\":"
                                     "\"Search text or regex inside files. Use the optional 'glob' "
                                     "parameter (e.g. '*.c') to filter files by name—never combine "
                                     "find_files with grep via shell pipes. No shell and no approval "
                                     "round: PATH is a directory or single file relative "
                                     "to the workspace (default \\\".\\\"). PATTERN is a POSIX extended "
                                     "regular expression matched per line; a plain word works, and regex "
                                     "metacharacters must be escaped to match them literally. GLOB "
                                     "filters searched files by path (fnmatch: * crosses directories, {c,h} "
                                     "alternation) and "
                                     "CASE_FOLD matches case-insensitively. CONTEXT (0-16, larger values "
                                     "clamp) pulls that many lines around each match into the same reply — "
                                     "context rows share the path:line:text shape and a -- row separates "
                                     "disjoint groups — so one call pins exact text for a patch without a "
                                     "follow-up read_file. Output is one path:line:text row "
                                     "per matching line, capped like read_file; hidden entries and symlinks "
                                     "are skipped, binary files are skipped whole, and .gitignore rules "
                                     "apply inside a git repository.\","
                                     "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                     "\"pattern\":{\"type\":\"string\",\"description\":"
                                     "\"POSIX extended regex matched against each line.\"},"
                                     "\"path\":{\"type\":\"string\",\"description\":"
                                     "\"Directory or file to search, relative to the workspace; default \\\".\\\".\"},"
                                     "\"glob\":{\"type\":\"string\",\"description\":"
                                     "\"Only search files whose path matches this glob, e.g. \\\"*.c\\\" or \\\"*.{c,h}\\\".\"},"
                                     "\"case_fold\":{\"type\":\"boolean\",\"description\":"
                                     "\"Match case-insensitively; default false.\"},"
                                     "\"context\":{\"type\":\"integer\",\"description\":"
                                     "\"Lines of context around each match, before and after; 0-16, larger values clamp to 16.\"}},"
                                     "\"required\":[\"pattern\"]}}},"
                                     "{\"type\":\"function\",\"function\":{"
                                     "\"name\":\"find_files\",\"description\":"
                                     "\"List file paths matching a filename glob (e.g. '*.c'). Matches "
                                     "file names only; to search contents inside matching files, call "
                                     "grep with 'glob' directly. No shell and no approval round: "
                                     "GLOB matches each entry's path relative to "
                                     "the search root with * crossing directories and {c,h} "
                                     "alternation, so \\\"*.c\\\" reaches "
                                     "src/main.c, \\\"src/*.c\\\" stays scoped, and \\\"*.{c,h}\\\" covers "
                                     "both suffixes. PATH sets the search root "
                                     "(default \\\".\\\"); matched directories list with a trailing slash and "
                                     "are still descended. Output is one path per line, capped; hidden "
                                     "entries and symlinks are skipped, and .gitignore rules apply inside "
                                     "a git repository.\","
                                     "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                     "\"glob\":{\"type\":\"string\",\"description\":"
                                     "\"Glob matched against entry paths relative to the search root.\"},"
                                     "\"path\":{\"type\":\"string\",\"description\":"
                                     "\"Directory to search under, relative to the workspace; default \\\".\\\".\"},"
                                     "\"type\":{\"type\":\"string\",\"enum\":[\"file\",\"dir\"],"
                                     "\"description\":\"List only files, or only directories; default both.\"}},"
                                     "\"required\":[\"glob\"]}}},"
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
                                     "\"name\":\"write_file\",\"description\":"
                                     "\"Create a new file with the full CONTENT in one shot - cleaner than an "
                                     "empty SEARCH block for whole files and safer than a shell heredoc. The "
                                     "file is written with exactly one trailing newline, passes the same "
                                     "approval and undo journal as search_replace, and an existing file is "
                                     "refused: edit those with search_replace instead. Keep CONTENT well under "
                                     "16 KB (larger bodies travel through the transport's delivery bound); it "
                                     "must not contain a whole line that is a patch marker (<<<<<<< SEARCH, "
                                     "=======, >>>>>>> REPLACE).\","
                                     "\"parameters\":{\"type\":\"object\",\"properties\":{"
                                     "\"path\":{\"type\":\"string\",\"description\":"
                                     "\"File path relative to the workspace, or absolute inside it.\"},"
                                     "\"content\":{\"type\":\"string\",\"description\":"
                                     "\"The full file body; a trailing newline is added if missing.\"}},"
                                     "\"required\":[\"path\",\"content\"]}}},"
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
     read-only analyst set, and the wrap-up window's final request
     carries no tools array at all. */
  if (!tools_suppressed && !cli_no_shell ()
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
     store is per-workspace, not per-conversation — except the wrap-up
     window's final request, which carries no tools array at all. */
  if (!tools_suppressed
      && buffer_append_string (&buffer, ",{\"type\":\"function\",\"function\":{"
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
  /* Delegation never nests: subagents do not see the task tool, and the
     wrap-up window's final request carries no tools array at all. */
  if (!subagent_depth && !tools_suppressed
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
  if (!subagent_depth && !tools_suppressed && ask_user_enabled && !cli_no_ask ()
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

    for (tool_index = 0; !tools_suppressed && !cli_no_lisp_tools () && tool_index < lisp_tool_count ();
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
  if (!tools_suppressed && buffer_append_string (&buffer, "],\"tool_choice\":\"auto\"") < 0)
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
