/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include "dispatch.h"
#include "state.h"
#include "style.h"
#include "util.h"

int
write_all (int fd, const char *data, size_t length)
{
  while (length > 0)
    {
      ssize_t written = write (fd, data, length);
      if (written < 0)
        {
          if (errno == EINTR)
            continue;
          return -1;
        }
      if (written == 0)
        return -1;
      data += written;
      length -= (size_t)written;
    }
  return 0;
}

size_t
sanitize_data_text (char *output, size_t capacity, const char *data, size_t length)
{
  static const char digits[] = "0123456789abcdef";
  size_t position = 0;
  size_t index;

  if (capacity == 0)
    return 0;
  /* Keep room behind the worst four-byte escape an iteration can emit. */
  for (index = 0; index < length && position + 4 < capacity; index++)
    {
      unsigned char byte = (unsigned char)data[index];

      if (byte == '\n' || byte == '\r' || byte == '\t' || (byte >= 0x20 && byte != 0x7f))
        output[position++] = (char)byte;
      else
        {
          output[position++] = '\\';
          output[position++] = 'x';
          output[position++] = digits[byte >> 4];
          output[position++] = digits[byte & 15];
        }
    }
  output[position] = 0;
  return index;
}

int
buffer_append (Buffer *buffer, const char *data, size_t length)
{
  /* Keep the terminator's byte and write it: renders land in buffers
     their callers read as C strings, and a render that fills the
     buffer to its last byte - or simply a shorter re-render of a
     buffer an earlier render already filled - would otherwise tail
     into whatever bytes sit past its end. */
  if (length >= buffer->capacity - buffer->length)
    return -1;
  memcpy (buffer->data + buffer->length, data, length);
  buffer->length += length;
  buffer->data[buffer->length] = 0;
  return 0;
}

int
buffer_append_string (Buffer *buffer, const char *data)
{
  return buffer_append (buffer, data, strlen (data));
}

__attribute__ ((format (printf, 2, 3))) int
buffer_append_formatted (Buffer *buffer, const char *format, ...)
{
  char text[MAX_LINE];
  va_list arguments;
  int length;

  va_start (arguments, format);
  length = vsnprintf (text, sizeof (text), format, arguments);
  va_end (arguments);
  if (length < 0)
    return -1;
  return buffer_append (buffer, text, (size_t)length);
}

size_t
utf8_sequence_length (const char *data, size_t length)
{
  unsigned char lead = (unsigned char)data[0];
  unsigned char minimum = 0x80;
  unsigned char maximum = 0xBF;
  size_t expected;
  size_t index;

  if (lead < 0x80)
    return 1;
  /* 0xC0 and 0xC1 start nothing but overlong ASCII; 0xF5 and beyond pass
     U+10FFFF. */
  if (lead < 0xC2 || lead > 0xF4)
    return 0;
  expected = lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
  if (length < expected)
    return 0;
  for (index = 1; index < expected; index++)
    if (((unsigned char)data[index] & 0xC0) != 0x80)
      return 0;
  /* The lead range already rejects the overlong two-byte forms and values
     past U+10FFFF; these second-byte windows also reject the overlong
     three- and four-byte forms and both surrogate halves. */
  if (lead == 0xE0)
    minimum = 0xA0;
  else if (lead == 0xED)
    maximum = 0x9F;
  else if (lead == 0xF0)
    minimum = 0x90;
  else if (lead == 0xF4)
    maximum = 0x8F;
  if ((unsigned char)data[1] < minimum || (unsigned char)data[1] > maximum)
    return 0;
  return expected;
}

int
append_json_string_body (Buffer *buffer, const char *data, size_t length)
{
  static const char digits[] = "0123456789abcdef";
  size_t index;

  for (index = 0; index < length; index++)
    {
      unsigned char byte = (unsigned char)data[index];
      char escaped[7];
      size_t sequence;

      if (byte == '"' || byte == '\\')
        {
          escaped[0] = '\\';
          escaped[1] = (char)byte;
          if (buffer_append (buffer, escaped, 2) < 0)
            return -1;
        }
      else if (byte == '\b' || byte == '\f' || byte == '\n' || byte == '\r' || byte == '\t')
        {
          escaped[0] = '\\';
          escaped[1] = (char)(byte == '\b' ? 'b' : byte == '\f' ? 'f' : byte == '\n' ? 'n' : byte == '\r' ? 'r' : 't');
          if (buffer_append (buffer, escaped, 2) < 0)
            return -1;
        }
      else if (byte < 0x20)
        {
          snprintf (escaped, sizeof (escaped), "\\u%04x", (unsigned int)byte);
          if (buffer_append (buffer, escaped, 6) < 0)
            return -1;
        }
      else
        {
          sequence = byte < 0x80 ? 1 : utf8_sequence_length (data + index, length - index);
          if (sequence != 0)
            {
              if (buffer_append (buffer, data + index, sequence) < 0)
                return -1;
              index += sequence - 1;
            }
          else
            {
              /* Five body bytes — the escaped backslash, then xNN — so the
                 decoded string holds the four-character notation. */
              escaped[0] = '\\';
              escaped[1] = '\\';
              escaped[2] = 'x';
              escaped[3] = digits[byte >> 4];
              escaped[4] = digits[byte & 15];
              if (buffer_append (buffer, escaped, 5) < 0)
                return -1;
            }
        }
    }
  return 0;
}

int
append_json_string (Buffer *buffer, const char *data, size_t length)
{
  if (buffer_append_string (buffer, "\"") < 0 || append_json_string_body (buffer, data, length) < 0
      || buffer_append_string (buffer, "\"") < 0)
    return -1;
  return 0;
}

int
append_json_text (Buffer *buffer, const char *data)
{
  return append_json_string (buffer, data, strlen (data));
}

int
append_xml_escaped (Buffer *buffer, const char *data, size_t length)
{
  size_t index;

  for (index = 0; index < length; index++)
    {
      const char *replacement = NULL;

      switch (data[index])
        {
        case '&':
          replacement = "&amp;";
          break;
        case '<':
          replacement = "&lt;";
          break;
        case '>':
          replacement = "&gt;";
          break;
        case '\"':
          replacement = "&quot;";
          break;
        case '\'':
          replacement = "&apos;";
          break;
        default:
          if (buffer_append (buffer, data + index, 1) < 0)
            return -1;
          continue;
        }
      if (buffer_append_string (buffer, replacement) < 0)
        return -1;
    }
  return 0;
}

int
append_xml_text (Buffer *buffer, const char *data)
{
  return append_xml_escaped (buffer, data, strlen (data));
}

void
trim_spaces (char *text)
{
  size_t length = strlen (text);
  size_t start = 0;

  while (start < length && (text[start] == ' ' || text[start] == '\t'))
    start++;
  while (
      length > start
      && (text[length - 1] == ' ' || text[length - 1] == '\t' || text[length - 1] == '\r' || text[length - 1] == '\n'))
    length--;
  memmove (text, text + start, length - start);
  text[length - start] = 0;
}

void
strip_quotes (char *text)
{
  size_t length = strlen (text);

  if (length < 2)
    return;
  if ((text[0] == '"' && text[length - 1] == '"') || (text[0] == '\'' && text[length - 1] == '\''))
    {
      memmove (text, text + 1, length - 2);
      text[length - 2] = 0;
    }
}

/* Terminal output seam. Every byte the agent prints funnels through
   these functions so styling, line capping, and the partial-line
   flag stay in one place. terminal_styling_set () configures the
   styling once before the first byte of output. */
static int terminal_styling;
/* True when the last byte written to stdout left the cursor mid-line. */
static int output_partial_line;
/* /quiet: keep AI-run command output off screen — a one-line fold marker
   with the totals replaces the stream. Display only — the model's bounded
   tail is built by append_bounded_output, so the conversation never sees
   this fold. */
static int quiet_output;
/* Request-thread output deferral (see the block below print_line_break):
   print_formatted and print_line_break consult these first. */
static int deferred_self (void);
static int defer_line (const char *text);

void
terminal_styling_set (int enabled)
{
  terminal_styling = enabled;
}

void
print_partial_line_reset (void)
{
  output_partial_line = 0;
}

void
print_set_quiet (int enabled)
{
  quiet_output = enabled;
}

int
print_quiet (void)
{
  return quiet_output;
}

/* One label table for both display surfaces: this function classifies,
   terminal_style below maps the class to an ANSI escape for the plain
   terminal, and the TUI's line_style maps it to a color pair. */
LineStyleClass
line_style_class (const char *text)
{
  while (*text == '\n' || *text == '\r')
    text++;
  if (strncmp (text, "error:", 6) == 0 || strncmp (text, "Error:", 6) == 0
      || strncmp (text, "[error]", 7) == 0)
    return LINE_STYLE_ERROR;
  if (strncmp (text, "[AI Response]", 13) == 0 || strncmp (text, "[AI requests command]", 21) == 0
      || strncmp (text, "[AI requests patch]", 19) == 0 || strncmp (text, "[AI reads file", 14) == 0
      || strncmp (text, "[AI lists dir]", 14) == 0 || strncmp (text, "[AI starts job]", 15) == 0
      || strncmp (text, "[AI stops job]", 14) == 0 || strncmp (text, "[AI memory tool]", 16) == 0
      || strncmp (text, "[AI greps]", 10) == 0 || strncmp (text, "[AI finds files]", 16) == 0
      || strncmp (text, "[btw]", 5) == 0)
    return LINE_STYLE_AI;
  if (strncmp (text, "[You]", 5) == 0 || strncmp (text, "[steer]", 7) == 0)
    return LINE_STYLE_USER;
  if (strncmp (text, "[AI request", 12) == 0 || strncmp (text, "[live steering", 14) == 0
      || strncmp (text, "[command", 8) == 0 || strncmp (text, "[context", 8) == 0
      || strncmp (text, "[skill]", 7) == 0 || strncmp (text, "[shell", 6) == 0
      || strncmp (text, "[job", 4) == 0 || strncmp (text, "[Task state", 11) == 0
      || strncmp (text, "[task", 5) == 0 || strncmp (text, "[force mode", 11) == 0
      || strncmp (text, "[quiet mode", 11) == 0 || strncmp (text, "[retrying", 9) == 0
      || strncmp (text, "[usage]", 7) == 0 || strncmp (text, "[session]", 9) == 0
      || strncmp (text, "[file read", 10) == 0 || strncmp (text, "[treadmill", 10) == 0
      || strncmp (text, "[wrap-up", 8) == 0 || strncmp (text, "[final-round", 12) == 0
      || strncmp (text, "[stall", 6) == 0
      || strncmp (text, "[dir listing", 12) == 0 || strncmp (text, "[grep: ", 7) == 0
      || strncmp (text, "[find: ", 7) == 0 || strncmp (text, "[patch applied", 14) == 0
      || strncmp (text, "[undo", 5) == 0 || strncmp (text, "[trust", 6) == 0
      || strncmp (text, "[memory]", 8) == 0)
    return LINE_STYLE_STATUS;
  return LINE_STYLE_NONE;
}

static const char *
terminal_style (const char *text)
{
  if (!terminal_styling)
    return NULL;
  switch (line_style_class (text))
    {
    case LINE_STYLE_ERROR:
      return "\033[1;31m";
    case LINE_STYLE_STATUS:
      return "\033[1;35m";
    case LINE_STYLE_AI:
      return "\033[1;36m";
    case LINE_STYLE_USER:
      return "\033[1;32m";
    default:
      return NULL;
    }
}

__attribute__ ((format (printf, 1, 2)))
void
print_formatted (const char *format, ...)
{
  char text[MAX_LINE];
  va_list arguments;
  const char *style;
  int length;

  va_start (arguments, format);
  length = vsnprintf (text, sizeof (text), format, arguments);
  va_end (arguments);
  if (length < 0)
    return;
  /* vsnprintf reports the untruncated length; clamp to what text holds. */
  if (length >= (int)sizeof (text))
    length = (int)sizeof (text) - 1;
  /* The request thread queues its lines for the wait loop's drain: the
     loop owns the terminal choreography while the request runs. */
  if (defer_line (text))
    return;
  style = terminal_style (text);
  if (style != NULL)
    write_all (STDOUT_FILENO, style, strlen (style));
  if (write_all (STDOUT_FILENO, text, (size_t)length) < 0)
    {
      /* Output failures are not recoverable in this compact tool. */
    }
  else if (length > 0)
    output_partial_line = text[length - 1] != '\n';
  if (style != NULL)
    write_all (STDOUT_FILENO, "\033[0m", 4);
}

int
write_sanitized (const char *data, size_t length)
{
  char piece[MAX_LINE];
  size_t offset = 0;

  while (offset < length)
    {
      size_t consumed = sanitize_data_text (piece, sizeof (piece), data + offset, length - offset);

      if (consumed == 0)
        break;
      if (write_all (STDOUT_FILENO, piece, strlen (piece)) < 0)
        return -1;
      offset += consumed;
    }
  /* A newline survives escaping, so the last raw byte decides whether the
     cursor sits mid-line; an empty write leaves the state alone. */
  if (length > 0)
    output_partial_line = data[length - 1] != '\n';
  return 0;
}

void
print_data_line (const char *text, size_t length)
{
  char escaped[MAX_LINE];

  sanitize_data_text (escaped, sizeof (escaped), text, length);
  print_formatted ("%s\n", escaped);
}

void
print_folded_output (size_t bytes, const char *state)
{
  /* The /quiet pointer is advice for a reader who can type the command
     at the next prompt; a one-shot run took its flags at the command
     line and has no prompt left. */
  if (one_shot)
    print_formatted ("[output folded: %zu bytes, %s]\n", bytes, state);
  else
    print_formatted ("[output folded: %zu bytes, %s; /quiet shows all output]\n", bytes, state);
}

void
print_labeled_data (const char *label, const char *text)
{
  char escaped[MAX_LINE];

  sanitize_data_text (escaped, sizeof (escaped), text, strlen (text));
  print_formatted ("%s%s\n", label, escaped);
}

void
print_line_break (void)
{
  if (deferred_self ())
    return;
  if (output_partial_line)
    print_formatted ("\n");
}

/* Deferred output for the endpoint request thread. The wait loop drives a
   heartbeat row above the live steering input with cursor-relative escape
   sequences; a line written straight from the request thread moves the
   cursor underneath it and corrupts that dance. So transport marks the
   worker thread here, print_formatted and print_line_break called from it
   queue instead of writing, and the wait loop drains the queue on its own
   ticks — where the status row discipline applies — and once more at exit. */
static pthread_mutex_t defer_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_t defer_thread;
static int defer_thread_active;
#define MAX_DEFERRED_LINES 16
static char deferred_lines[MAX_DEFERRED_LINES][MAX_LINE];
static size_t deferred_count;
/* One status slot, latest wins: a retry notice replaces any earlier one
   the way a heartbeat repaint replaces the previous text. */
static char deferred_status[MAX_LINE];

static int
deferred_self (void)
{
  int active;

  pthread_mutex_lock (&defer_mutex);
  active = defer_thread_active && pthread_equal (defer_thread, pthread_self ());
  pthread_mutex_unlock (&defer_mutex);
  return active;
}

/* Queue this whole line; returns 1 when queued. Every print the request
   thread can make ends in a newline, and the drain re-adds it. */
static int
defer_line (const char *text)
{
  int queued = 0;

  pthread_mutex_lock (&defer_mutex);
  if (defer_thread_active && pthread_equal (defer_thread, pthread_self ()))
    {
      size_t length = strlen (text);

      if (length > 0 && text[length - 1] == '\n')
        length--;
      if (length > 0 && deferred_count < MAX_DEFERRED_LINES)
        {
          memcpy (deferred_lines[deferred_count], text, length);
          deferred_lines[deferred_count][length] = 0;
          deferred_count++;
        }
      queued = 1;
    }
  pthread_mutex_unlock (&defer_mutex);
  return queued;
}

void
output_defer_thread (pthread_t thread)
{
  pthread_mutex_lock (&defer_mutex);
  defer_thread = thread;
  defer_thread_active = 1;
  pthread_mutex_unlock (&defer_mutex);
}

void
output_defer_status (const char *text)
{
  pthread_mutex_lock (&defer_mutex);
  if (defer_thread_active && pthread_equal (defer_thread, pthread_self ()))
    {
      snprintf (deferred_status, sizeof (deferred_status), "%s", text);
      pthread_mutex_unlock (&defer_mutex);
      return;
    }
  pthread_mutex_unlock (&defer_mutex);
  print_line_break ();
  print_formatted ("%s\n", text);
}

void
output_drain_deferred (void (*erase) (void), void (*show) (const char *))
{
  char lines[MAX_DEFERRED_LINES][MAX_LINE];
  char status[MAX_LINE];
  size_t count;
  int have_status;
  size_t index;

  pthread_mutex_lock (&defer_mutex);
  count = deferred_count;
  deferred_count = 0;
  for (index = 0; index < count; index++)
    memcpy (lines[index], deferred_lines[index], MAX_LINE);
  have_status = deferred_status[0] != 0;
  memcpy (status, deferred_status, sizeof (status));
  deferred_status[0] = 0;
  pthread_mutex_unlock (&defer_mutex);
  if (count == 0 && !have_status)
    return;
  /* Transcript lines would strand the status row above them: clear it
     first, and the status re-show below re-reserves a row above the
     input line. */
  if (count > 0 && erase != NULL)
    erase ();
  for (index = 0; index < count; index++)
    {
      print_line_break ();
      print_formatted ("%s\n", lines[index]);
    }
  if (have_status)
    {
      if (show != NULL)
        show (status);
      else
        {
          print_line_break ();
          print_formatted ("%s\n", status);
        }
    }
}

/* The round/wrap-up/patch segment the working indicators share: ",
   round 3/128, wrapup 0/16, patch 1" when a model round is in flight,
   "" otherwise (the compaction fold's side request), and no wrapup
   pair when the window is off. The wrapup numerator counts requests
   since the window opened and rebases through it — 1/16 on the
   window's first request — clamped at the length, and 0 before entry
   (the window is reserved, not running). The pair carries two optional
   sub-parts, space-joined inside the comma group: @N, the request the
   window opened at, once one has (an early window lifted by its first
   edit drops it again), and nK, the ladder's notices so far this turn
   (stall nudge, window entries, the lift) once any fired. The patch
   count is the turn's landed edits, so a zero-patch stall reads
   patch 0 while it happens. */
void
round_progress_text (char *buffer, size_t capacity)
{
  int patches = dispatch_patches_applied ();

  buffer[0] = 0;
  if (round_current <= 0)
    return;
  if (wrapup_limit > 0)
    {
      int window_round = window_start > 0 ? round_current - window_start + 1 : 0;

      if (window_round < 0)
        window_round = 0;
      if (window_round > wrapup_limit)
        window_round = wrapup_limit;
      if (window_start > 0)
        snprintf (buffer, capacity, ", round %d/%d, wrapup %d/%d @%d n%d, patch %d", round_current,
                  round_limit, window_round, wrapup_limit, window_start, wrapup_notices, patches);
      else if (wrapup_notices > 0)
        snprintf (buffer, capacity, ", round %d/%d, wrapup %d/%d n%d, patch %d", round_current,
                  round_limit, window_round, wrapup_limit, wrapup_notices, patches);
      else
        snprintf (buffer, capacity, ", round %d/%d, wrapup %d/%d, patch %d", round_current, round_limit,
                  window_round, wrapup_limit, patches);
    }
  else
    snprintf (buffer, capacity, ", round %d/%d, patch %d", round_current, round_limit, patches);
}

void
live_steering_prompt (void)
{
  char progress[64];

  round_progress_text (progress, sizeof (progress));
  print_formatted ("[AI request active%s]\n[live steering active]\n", progress);
}

void
print_editor_prompt (const char *text)
{
  print_formatted ("%s", text);
}
