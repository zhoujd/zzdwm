/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_STATE_H
#define AI_STATE_H

#include <signal.h>
#include <stdbool.h>

/* The one shared runtime-state module: flags written or read from more
   than one module (the signal handler in ai.c, the request path in
   transport.c, the command and input paths in ai.c, steering.c, and
   run.c). They stay plain externs rather than accessors because
   `interrupted` is written from a signal handler and read in EINTR loops:
   every site must keep the exact volatile-qualified access, not a
   function call; the two mode flags below are plain parse-time and
   runtime state that several modules read.

   interrupted: set by SIGINT/SIGTERM; cleared before a command runs so a
   signal meant for the child is not mistaken for one meant for the agent;
   polled by the request receiver, the retry sleeper, and the idle prompt.

   esc_interrupted: set alongside interrupted when a lone ESC is read
   during live input (the TUI forwards the byte; a terminal sends it
   directly). It marks the abort as the ESC gesture: the request or
   command stops, but the session stays — ai.c clears both flags once
   the turn unwinds, where a SIGINT would have ended the run. Written
   and read on the main thread only.

   agent_exit_status: the process's exit status while it runs — EXIT_SUCCESS
   normally, EXIT_CANCELLED after SIGINT, EXIT_TIMEOUT after an API
   timeout (a command timeout is a recoverable tool result and never
   sets this). ai_main returns it at exit.

   one_shot: this run answers a single -e prompt and exits; set once in
   ai_main from the argument and never changed afterwards. Gates piped
   stdin prompts, /dev/tty fallbacks, and live input.

   ui_mode: the ncurses TUI drives this run; set from --ui at parse time
   and never changed afterwards. Gates terminal styling, prompt printing,
   and the subagent child's --no-shell fallback.

   full_access: commands and patches run without approval when set.
   Starts from --full-access; the intervention 'f'orce answers and the
   /force shell toggle flip it mid-run. */

extern volatile sig_atomic_t interrupted;
extern int esc_interrupted;
extern volatile sig_atomic_t agent_exit_status;
extern int one_shot;
extern int ui_mode;
extern bool full_access;

/* Round progress for the working indicators — the plain-terminal
   heartbeat transport.c refreshes and the banner util.c prints (whose
   round segment the TUI parses into its working border). round_current
   is the response in flight, 1-based within its turn: the initial
   request is 1, follow-up k is k+1, the limit's last request is
   round_limit. 0 means no round is in flight yet (process start, before
   the turn's first request) and the wait drops the segment. The
   compaction fold runs between the turn's rounds and deliberately
   leaves the counter as the turn left it, so a fold's wait keeps the
   segments under their rounds-consumed reading.
   round_limit mirrors max_tool_rounds until the turn enters the wrap-up
   grace, where ai.c extends it by the grace length. wrapup_limit holds
   that grace length in requests past the budget — AI_WRAPUP_ROUNDS
   clamped to a quarter of the budget, never fewer than one (0 collapses
   to that single final request) — and wrapup_current counts the grace
   requests consumed so far (0: still inside the budget, the pair is then
   omitted). wrapup_notices counts the ladder's notices so far this turn
   — the three advisory nudges and the grace's entry — never reset
   within the turn. The patch count the indicators show comes from
   dispatch_patches_applied, the conversation's landed edits — the
   parent's search_replace and write_file calls plus the landed edits
   drained subagents report. All written by
   ai.c before each request, all main-thread only. */
extern int round_current;
extern int round_limit;
extern int wrapup_limit;
extern int wrapup_current;
extern int wrapup_notices;

/* Trust list: the session-scoped set of command first words the human
   answered 't' to at the approval prompt. A command whose first word is
   trusted runs without the prompt — the workspace check and the
   sandbox still apply, and compound lines (anything holding ';', '&',
   or "||") always prompt, so trusting `grep` can never launder `rm`.
   Sixteen words of 63 characters is a working set, not a whitelist. In
   memory only: nothing persists across a restart, a subagent child
   re-execs with an empty list, and /untrust clears or drops entries. */
#define TRUSTED_PREFIX_MAX 16
#define TRUSTED_PREFIX_LENGTH 63

int trusted_prefix_count (void);
void trusted_prefix_add (const char *word);
void trusted_prefix_remove (const char *word);
void trusted_prefix_clear (void);
int trusted_prefix_find (const char *word);
const char *trusted_prefix_matches (const char *command);

#endif
