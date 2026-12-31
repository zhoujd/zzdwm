/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_STEERING_H
#define AI_STEERING_H

#include <stddef.h>

/* Live steering and interactive input: the steering ring that queues lines
   the human types while an AI request or a command runs, the one-character
   no-echo terminal window that reads them, and the line readers behind the
   intervention prompts. The ring, its mutex, and the terminal state are
   module-private.

   The live-input hooks are registered with the transport (see
   transport_set_live_input) and called directly from the command-execution
   loop; the readers are called from the intervention decisions. The
   one_shot and full_access flags they consult live in state.h. */

/* Whether at least one complete steering line is queued. */
int steering_available (void);

/* Drop every queued steering line (used when the conversation restarts). */
void steering_clear (void);

/* Drain every complete steering line into `steer` (newline-joined) and
   return 1 if any was appended, 0 if none, or -1 when they cannot fit
   (the buffer is left partially filled). */
int steering_append (char *steer, size_t capacity);

/* The live-input window. begin puts the terminal into one-character
   no-echo mode (skipped for piped one-shot runs), poll reads and echoes
   whatever has arrived and queues complete lines, end flushes the partial
   line and restores the terminal. Safe to call when no input is open.

   A lone ESC read by poll is the interrupt gesture: it sets the shared
   interrupted flag (plus the esc flag in state.h that keeps the session
   alive) instead of joining the steering line. An escape sequence —
   arrow and function keys — has bytes behind the ESC and is dropped
   whole; it never carried meaning for the steering line. */
void steering_begin_live_input (void);
void steering_poll_live_input (void);
void steering_end_live_input (void);

/* The waiting heartbeat the transport refreshes while a request runs. show
   prints the counter: with an echo-configured terminal it owns a reserved
   row directly above the live steering input line, so the counter and the
   text being typed never overwrite each other; without one (piped runs,
   the TUI's pipe-driven backend) it prints in place on the current row.
   erase reclaims it: the reserved row is deleted and the input line moves
   up into its place, or the in-place counter is blanked over its own
   width. Both are no-ops when no heartbeat is on screen; erase must run
   while the cursor is still parked on the input line, before whatever
   output follows moves it. */
void steering_show_heartbeat (const char *text);
void steering_erase_heartbeat (void);

/* Whether C-J / Enter can be told apart (a real terminal is attached). */
int steering_multiline_keys_active (void);

/* Register the idle activity the piped line readers run while they wait:
   with a hook set, the wait polls stdin in half-second slices and calls
   the hook on each timeout, so background-job exits reach the screen
   while a piped prompt (the TUI) idles. NULL (the default) keeps the
   plain blocking wait. */
void steering_set_idle_hook (void (*hook) (void));

/* Run one line as a whitelisted state command — the same shapes the
   [You] prompt loop accepts — and return whether it ran. The drain
   filter in ai.c calls it per queued line, and the one-letter decision
   menus in run.c call it on an unrecognized answer, so a /force typed
   at an approval or steer prompt runs on the spot instead of dying as
   an invalid answer. A line that runs may be edited in place (the
   argument trims), so callers pass a buffer they can spare. */
int run_steered_command (char *line, size_t length);

/* Read one line (`steering_read_multiline`) or a multi-line block from
   stdin into `buffer`, printing the prompts; return 0, or -1 on EOF or
   when the input cannot fit. The interactive variants fall back to
   /dev/tty for one-shot runs with piped stdin, since their answers must
   come from the human, not the pipe. */
int steering_read_multiline (const char *prompt, const char *continuation_prompt, char *buffer, size_t capacity);
int steering_read_interactive_line (const char *prompt, char *buffer, size_t capacity);
int steering_read_interactive_multiline (const char *prompt, const char *continuation_prompt, char *buffer,
                                        size_t capacity);

#endif
