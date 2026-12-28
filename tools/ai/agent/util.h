/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_UTIL_H
#define AI_UTIL_H

#include <pthread.h>
#include <stddef.h>

/* Leaf helpers shared across the agent modules: whole-buffer writes,
   bounded append and escape primitives over caller-owned Buffer storage,
   UTF-8 gating for endpoint-bound bytes, and in-place text trimming.
   Everything here is a pure function over storage the caller owns —
   nothing holds state, opens files, talks to the network, or writes to
   the terminal. The print seam at the end of this file is the one
   exception: it holds the terminal styling and partial-line state
   and writes to the standard output. */

#define MAX_LINE 8192

typedef struct
{
  char *data;
  size_t capacity;
  size_t length;
} Buffer;

/* Write the whole buffer, retrying after EINTR. Returns 0 on success and
   -1 on a write error or a zero-byte write. */
int write_all (int fd, const char *data, size_t length);

/* Data-derived text — model answers, tool output, endpoint messages — is
   content, not a terminal program: one stray "ESC ( 0" inside a streamed
   answer leaves the terminal in the DEC graphics charset, and every later
   line renders as line drawing until something resets it. Such bytes
   therefore reach the screen with their control bytes rendered visible:
   \n, \r, and \t are text structure and pass through, every other control
   byte and DEL prints as \xNN in the notation escape_line already quotes
   for the model, and bytes 0x80 and above are untouched UTF-8. Nothing is
   concealed, and nothing written this way can reprogram the terminal.
   Returns the number of input bytes consumed; the output is always
   NUL-terminated. */
size_t sanitize_data_text (char *output, size_t capacity, const char *data, size_t length);

/* Append length bytes to the buffer without growing it. Returns 0, or -1
   when the data does not fit. */
int buffer_append (Buffer *buffer, const char *data, size_t length);

/* Append the bytes of a NUL-terminated string, not its terminator.
   Returns 0, or -1 when it does not fit. */
int buffer_append_string (Buffer *buffer, const char *data);

/* Append printf-formatted text, bounded by MAX_LINE, to the buffer.
   Returns 0, or -1 on a formatting or capacity failure. */
__attribute__ ((format (printf, 2, 3)))
int buffer_append_formatted (Buffer *buffer, const char *format, ...);

/* Byte length of the UTF-8 sequence starting at data[0], bounded by the
   remaining length: 1 for ASCII, 2 to 4 for a well-formed sequence, and 0
   when those bytes cannot decode — a lone continuation, an overlong form,
   a surrogate half, a value past U+10FFFF, or a sequence cut short at the
   end of the buffer. The endpoint decodes the whole request body as UTF-8
   and answers HTTP 400 when it cannot, so this gate is what every byte
   embedded in a request has to pass. */
size_t utf8_sequence_length (const char *data, size_t length);

/* Append the body of one JSON string: structural bytes as JSON escapes,
   and multi-byte UTF-8 passed through only when it decodes. Tool output,
   file bodies, and piped context arrive as raw bytes, and a file or
   command that is not UTF-8 must not reach the endpoint verbatim — the
   body stops being decodable and every request fails with HTTP 400.
   Each undecodable byte is instead quoted as \xNN, the notation the
   patch errors and the terminal echo already use, so the byte stays
   visible to the model and nothing is silently replaced. */
int append_json_string_body (Buffer *buffer, const char *data, size_t length);

/* Append one complete JSON string value, opening and closing quotes
   included. Returns 0, or -1 on a capacity failure. */
int append_json_string (Buffer *buffer, const char *data, size_t length);

/* Append a NUL-terminated string as one complete JSON string value.
   Returns 0, or -1 on a capacity failure. */
int append_json_text (Buffer *buffer, const char *data);

/* Append bytes with the XML specials escaped as entities. Returns 0, or
   -1 on a capacity failure. */
int append_xml_escaped (Buffer *buffer, const char *data, size_t length);

/* Append a NUL-terminated string with the XML specials escaped as
   entities. Returns 0, or -1 on a capacity failure. */
int append_xml_text (Buffer *buffer, const char *data);

/* Strip leading spaces and tabs and trailing spaces, tabs, carriage
   returns, and newlines in place. */
void trim_spaces (char *text);

/* Remove one matched pair of surrounding double or single quotes in
   place. */
void strip_quotes (char *text);

/* Terminal output seam: the printers every module funnels bytes
   through, plus the pair of functions that configure their state. */

/* Enable or disable prefix styling for the printers below; call once
   before the first byte of output. */
void terminal_styling_set (int enabled);

/* Clear the partial-line flag so the next status marker starts on
   its own line. */
void print_partial_line_reset (void);

/* Print one formatted line to the terminal: capped at MAX_LINE,
   styled by terminal_style (), and tracked in the partial-line
   flag. */
__attribute__ ((format (printf, 1, 2)))
void print_formatted (const char *format, ...);

/* Echo data text of any size with sanitize_data_text's escapes, in
   bounded pieces so a stream stays O(n). */
int write_sanitized (const char *data, size_t length);

/* /quiet state: when set, AI-run command and tool output folds on screen
   instead of streaming (print_folded_output below). The fold is
   display-only — the model still receives the full bounded output tail. */
void print_set_quiet (int enabled);
int print_quiet (void);

/* Print the folded view of one command capture: a single marker line with
   the total bytes and a short caller-supplied state text (an exit status,
   a running note). The output itself stays off screen — the command line
   and the state are what the fold keeps visible. The "/quiet shows all
   output" pointer rides along only for interactive runs; a one-shot has
   no prompt to type it at. */
void print_folded_output (size_t bytes, const char *state);

/* One line of data text with the same escapes, printed through
   print_formatted so its length cap and prefix styling match the raw
   text it replaces. */
void print_data_line (const char *text, size_t length);

/* A constant label with one data string appended on the same line: the
   combined text keeps the label's styling, and the data keeps its
   escapes. */
void print_labeled_data (const char *label, const char *text);

/* Status markers must start on their own line; streamed deltas or command
   output can leave the cursor mid-line, so step below that first. */
void print_line_break (void);

/* Deferred output for the endpoint request thread: its prints must not
   race the wait loop's terminal choreography. output_defer_thread marks
   the worker thread, after which print_formatted and print_line_break
   called from it queue instead of writing. output_defer_status records
   the one current status text (a retry notice) for the status row above
   the live steering input. output_drain_deferred prints the queue — the
   wait loop calls it on its ticks with the row handlers it registered,
   and at request exit with NULL show so everything lands as plain lines;
   erase is the row clear the lines run through when present. */
void output_defer_thread (pthread_t thread);
void output_defer_status (const char *text);
void output_drain_deferred (void (*erase) (void), void (*show) (const char *));

/* Print the two-line banner shown while a request runs with
   live steering active. */
void live_steering_prompt (void);

/* Render the round/wrap-up progress segment both working indicators
   append — ", round 3/128, wrapup 3/16" — from the state ai.c publishes
   per request, or "" when no model round is in flight. */
void round_progress_text (char *buffer, size_t capacity);

/* The terminal editor prints its prompts through this so labels keep
   their colors on redraws. */
void print_editor_prompt (const char *text);

#endif
