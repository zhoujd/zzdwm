/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_CLI_H
#define AI_CLI_H

/* The command-line surface: the usage text, the session-name rule, and
   the argument parser. Parsing runs once at startup and fills
   module-private parse-time state; the rest of the agent reads it
   through the getters below rather than sharing variables. The one
   exception is the -f attachment flag: the attachment queue also grows
   at runtime (/file and @ commands) and drains after each prompt, so
   the array stays with the command loop and the parser appends through
   the registered collector.

   Parsing exits the process itself for --help, --version, and
   --init-config, and returns -1 (with the message already printed on
   stderr) for every usage error; ai_main maps that to exit status 2.
   full_access, ui_mode, and the session flags go to their own modules
   (state.h, session.h) as they always did. */

/* Append one -f path to the attachment queue. Returns 0, or -1 when the
   budget is full (MAX_ATTACHMENTS). Registered once from ai_main before
   parsing. */
typedef int (*CliAttachmentCollector) (const char *path);
void cli_set_attachment_collector (CliAttachmentCollector collector);

/* Parse argv; see above for the exit and error contract. */
int cli_parse_arguments (int argc, char **argv);

/* The parsed values: NULL or -1 (timeout) means the flag was absent.
   workspace_directory is the -C directory before resolution; the
   session helpers below are unset until parsing finished. The -l/--load
   Lisp startup files keep command-line order; cli_load_path returns
   NULL past cli_load_count. The --add-dir grants keep the same
   command-line order; cli_add_dir_path returns NULL past
   cli_add_dir_count. The grants mean something only under -C, and
   parsing accepts them either way. The --btw side question is the
   one-shot analogue of -e; --btw excludes -e and the session flags. */
const char *cli_workspace_directory (void);
const char *cli_model_override (void);
const char *cli_think_override (void);
const char *cli_thinking_level (const char *level);
const char *cli_exec_prompt (void);
const char *cli_btw_question (void);
int cli_timeout_override (void);
int cli_no_shell (void);
int cli_no_lisp_tools (void);
int cli_no_vcs (void);
int cli_no_ask (void);
int cli_no_agents (void);
int cli_quiet (void);
int cli_session_continue (void);
const char *cli_session_resume_path (void);

/* Pre-flight session verbs, parsed here but run by ai_main once the
   workspace is entered: cli_session_verb returns 0 for the default
   conversational run, 1 after --list, 2 after --prune, and the days
   value is the parsed --prune horizon. Both verbs exclude -S,
   --continue, and --resume in any argument order. */
int cli_session_verb (void);
long cli_session_prune_days (void);
int cli_load_count (void);
const char *cli_load_path (int index);

/* The --add-dir extra-directory grants, in command-line order. */
int cli_add_dir_count (void);
const char *cli_add_dir_path (int index);

#endif
