/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include "def.h"
#include "editor.h"
#include "state.h"
#include "steering.h"
#include "util.h"

#define MAX_STEERING_LINES 64

typedef struct
{
  char text[MAX_COMMAND];
  int complete;
} SteeringLine;

static SteeringLine steering_input[MAX_STEERING_LINES];
static size_t steering_read_index;
static size_t steering_write_index;
static pthread_mutex_t steering_mutex = PTHREAD_MUTEX_INITIALIZER;

typedef struct
{
  struct termios original_terminal;
  char line[MAX_COMMAND];
  size_t line_length;
  size_t line_start;
  int input_flags;
  int terminal_configured;
  int input_open;
} LiveInput;

static LiveInput live_input;

/* The waiting heartbeat the transport refreshes while the model thinks. On
   an echo-configured terminal it owns the row directly above the steering
   input line; without one it prints in place on the current row. */
static int heartbeat_row;
static char heartbeat_text[64];

static int
take_steering (char *buffer, size_t capacity)
{
  int available = 0;

  pthread_mutex_lock (&steering_mutex);
  if (steering_input[steering_read_index].complete)
    {
      SteeringLine *line = &steering_input[steering_read_index];

      if (strlen (line->text) < capacity)
        {
          strcpy (buffer, line->text);
          available = 1;
        }
      line->complete = 0;
      steering_read_index = (steering_read_index + 1) % MAX_STEERING_LINES;
    }
  pthread_mutex_unlock (&steering_mutex);
  return available;
}

int
steering_append (char *steer, size_t capacity)
{
  char line[MAX_COMMAND];
  size_t used;
  int appended = 0;

  if (capacity == 0)
    return -1;
  used = strlen (steer);
  while (take_steering (line, sizeof (line)))
    {
      size_t line_length = strlen (line);

      if (line_length == 0)
        continue;
      if (used != 0 && used + 1 >= capacity)
        return -1;
      if (line_length >= capacity - used - (used != 0 ? 1 : 0))
        return -1;
      if (used != 0)
        steer[used++] = '\n';
      memcpy (steer + used, line, line_length + 1);
      used += line_length;
      appended = 1;
    }
  return appended;
}

static void
queue_live_line (const char *text, size_t length)
{
  SteeringLine *slot;
  int queued = 0;

  pthread_mutex_lock (&steering_mutex);
  slot = &steering_input[steering_write_index];
  if (!slot->complete)
    {
      memcpy (slot->text, text, length + 1);
      slot->complete = 1;
      steering_write_index = (steering_write_index + 1) % MAX_STEERING_LINES;
      queued = 1;
    }
  pthread_mutex_unlock (&steering_mutex);
  if (queued)
    print_labeled_data ("[live steering queued]: ", text);
  else
    print_formatted ("[live steering dropped]: steering queue is full\n");
}

static void
erase_live_input (size_t length)
{
  /* Only the text after the last newline is on screen; erase and redraw
     that current line instead of the whole multi-line buffer. */
  if (length > live_input.line_length - live_input.line_start)
    length = live_input.line_length - live_input.line_start;
  if (length == 0)
    return;
  live_input.line_length -= length;
  live_input.line[live_input.line_length] = 0;
  if (live_input.terminal_configured)
    print_formatted ("\r\33[K%s", live_input.line + live_input.line_start);
}

void
steering_show_heartbeat (const char *text)
{
  if (!live_input.terminal_configured)
    /* No terminal to dance on (piped runs, the TUI's backend): the counter
       prints in place, and the \r suffix parks the cursor at column 0 so
       the next output, whoever prints it, starts on a fresh visual line. */
    print_formatted ("\r%s\r", text);
  else if (!heartbeat_row)
    {
      /* First show reserves the row above the input line: clear the row
         the cursor is on for the counter, newline onto the fresh input row
         below it, and re-echo the input so the cursor parks at its end and
         typed characters keep landing there. */
      print_formatted ("\r\33[K%s\r\n%s", text, live_input.line + live_input.line_start);
      heartbeat_row = 1;
    }
  else
    /* Later shows repaint both rows: up one row, clear and print the
       counter, back down, clear and re-echo the input line. */
    print_formatted ("\r\33[1A\33[K%s\r\33[1B\33[K%s", text, live_input.line + live_input.line_start);
  snprintf (heartbeat_text, sizeof (heartbeat_text), "%s", text);
}

void
steering_erase_heartbeat (void)
{
  if (!live_input.terminal_configured)
    {
      if (heartbeat_text[0] != 0)
        print_formatted ("\r%*s\r", (int)strlen (heartbeat_text), "");
    }
  else if (heartbeat_row)
    {
      /* DL deletes the reserved row; the input line shifts up into its
         place and the re-echo parks the cursor at the input text's end,
         so the next typed character lands correctly. */
      print_formatted ("\r\33[1A\33[M%s", live_input.line + live_input.line_start);
      heartbeat_row = 0;
    }
  heartbeat_text[0] = 0;
}

/* Put the terminal into one-character no-echo mode so steering lines can
   be read while a request or a command runs. Registered as the transport's
   live-input hook and called directly by the command-execution loop; the
   return value was always 0 and every caller ignored it, so both call
   shapes are void. */
void
steering_begin_live_input (void)
{
  struct termios terminal;
  int flags;

  live_input.line_length = 0;
  live_input.line_start = 0;
  live_input.terminal_configured = 0;
  heartbeat_row = 0;
  heartbeat_text[0] = 0;
  if (one_shot && !isatty (STDIN_FILENO))
    {
      live_input.input_open = 0;
      return;
    }
  flags = fcntl (STDIN_FILENO, F_GETFL, 0);
  live_input.input_open = flags >= 0;
  if (!live_input.input_open)
    return;
  live_input.input_flags = flags;
  if (fcntl (STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) < 0)
    {
      live_input.input_open = 0;
      return;
    }
  if (tcgetattr (STDIN_FILENO, &live_input.original_terminal) != 0)
    return;
  terminal = live_input.original_terminal;
  /* The line is echoed by poll_live_input itself; keep the terminal
     driver from echoing every character a second time. */
  terminal.c_lflag &= ~(ICANON | ECHO | ECHONL);
  terminal.c_cc[VMIN] = 0;
  terminal.c_cc[VTIME] = 0;
  if (tcsetattr (STDIN_FILENO, TCSANOW, &terminal) != 0)
    return;
  live_input.terminal_configured = 1;
}

void
steering_poll_live_input (void)
{
  char character;
  int queued_input = 0;

  if (!live_input.input_open)
    return;
  while (read (STDIN_FILENO, &character, 1) == 1)
    {
      if (character == '\n' || character == '\r')
        {
          if (live_input.line_length == 0 && queued_input)
            {
              queue_live_line ("", 0);
              queued_input = 0;
            }
          else if (live_input.line_length != 0)
            {
              /* A heartbeat row may sit above the line being committed;
                 drop it first so the counter does not stay stranded above
                 the transcript line that just printed. */
              if (heartbeat_row)
                steering_erase_heartbeat ();
              if (live_input.line_length < sizeof (live_input.line) - 1)
                live_input.line[live_input.line_length++] = '\n';
              live_input.line[live_input.line_length] = 0;
              queued_input = 1;
              live_input.line_start = live_input.line_length;
              if (live_input.terminal_configured)
                print_formatted ("\r\n");
            }
        }
      else if (character == 127 || character == 8)
        erase_live_input (1);
      else if (character == 4)
        erase_live_input (live_input.line_length);
      else if (character == 27)
        {
          struct pollfd descriptor = { STDIN_FILENO, POLLIN, 0 };
          int ready;

          /* ESC alone interrupts: it sets the shared interrupt flags —
             esc_interrupted keeps the session alive where a SIGINT would
             end it — and the request or command the wait loops are
             holding unwinds within their next 100ms tick. An escape
             sequence (arrow and function keys) instead has bytes right
             behind the ESC; a short poll tells the two apart, and the
             sequence drains and drops whole, since it never carried
             meaning for the steering line. */
          ready = poll (&descriptor, 1, 30);
          if (ready != 0)
            {
              while (read (STDIN_FILENO, &character, 1) == 1)
                ;
              continue;
            }
          esc_interrupted = 1;
          interrupted = 1;
          continue;
        }
      else if (character == 21)
        {
          size_t start = live_input.line_length;

          while (start != live_input.line_start
                 && live_input.line[start - 1] == ' ')
            start--;
          while (start != live_input.line_start
                 && live_input.line[start - 1] != ' '
                 && live_input.line[start - 1] != '\n')
            start--;
          erase_live_input (live_input.line_length - start);
        }
      else if (live_input.terminal_configured && character == 2)
        ;
      else if (live_input.terminal_configured && character == 6)
        ;
      else if (live_input.line_length < sizeof (live_input.line) - 1)
        {
          live_input.line[live_input.line_length++] = character;
          if (live_input.terminal_configured)
            write_all (STDOUT_FILENO, &character, 1);
        }
    }
}

void
steering_end_live_input (void)
{
  if (live_input.line_length != 0)
    {
      live_input.line[live_input.line_length] = 0;
      /* A partial line is still on screen; move below it before the
         queued notice reprints it. */
      if (live_input.terminal_configured
          && live_input.line_length != live_input.line_start)
        print_formatted ("\r\n");
      queue_live_line (live_input.line, live_input.line_length);
      live_input.line_length = 0;
    }
  live_input.line_start = 0;
  if (live_input.terminal_configured)
    tcsetattr (STDIN_FILENO, TCSANOW, &live_input.original_terminal);
  fcntl (STDIN_FILENO, F_SETFL, live_input.input_flags);
  live_input.terminal_configured = 0;
  live_input.input_open = 0;
}

int
steering_available (void)
{
  int available;

  pthread_mutex_lock (&steering_mutex);
  available = steering_input[steering_read_index].complete;
  pthread_mutex_unlock (&steering_mutex);
  return available;
}

void
steering_clear (void)
{
  pthread_mutex_lock (&steering_mutex);
  memset (steering_input, 0, sizeof (steering_input));
  steering_read_index = 0;
  steering_write_index = 0;
  pthread_mutex_unlock (&steering_mutex);
}

/* The idle activity read_line runs while no input is pending; see
   steering_set_idle_hook. */
static void (*idle_hook) (void);

void
steering_set_idle_hook (void (*hook) (void))
{
  idle_hook = hook;
}

/* A forwarded interrupt byte that lands while a line reader already owns
   stdin — the TUI armed the gesture just as the request ended — would
   prefix the next typed answer. Leading ESC bytes never begin legitimate
   input, so every reader drops them. */
static void
strip_leading_escapes (char *line)
{
  size_t skipped = 0;

  while (line[skipped] == 27)
    skipped++;
  if (skipped != 0)
    memmove (line, line + skipped, strlen (line + skipped) + 1);
}

/* Input drained from the pipe but not yet handed to a reader. A buffered
   fgets used to give this read-ahead for free: its FILE buffer swallowed
   a piped writer's whole submission at once, the first line went to its
   reader, and the rest waited where the live-input poller — which reads
   the pipe itself, so it must not find them — could not touch them,
   becoming later prompts instead of steering. The stash keeps that
   contract under the poll-based idle wait below. */
static char input_stash[MAX_LINE + 1];
static size_t input_stash_length;
static int input_stash_eof;
static int input_stash_discard;

/* Pull the next complete line out of the stash, truncated to the capacity
   a bounded read would have honored; return 0 when none is there. */
static int
take_stash_line (char *buffer, size_t capacity)
{
  char *newline = memchr (input_stash, '\n', input_stash_length);
  size_t length;

  if (newline == NULL)
    return 0;
  length = (size_t)(newline - input_stash);
  if (length >= capacity)
    length = capacity - 1;
  memcpy (buffer, input_stash, length);
  buffer[length] = 0;
  input_stash_length -= (size_t)(newline + 1 - input_stash);
  memmove (input_stash, newline + 1, input_stash_length);
  strip_leading_escapes (buffer);
  return 1;
}

/* Read one line of piped stdin into `buffer` (newline stripped, truncated
   at `capacity`); return 0, or -1 on EOF with nothing pending or a hard
   read error. The wait polls in half-second slices and hands each timeout
   to the idle hook — sleeping in a blocking read would hold every event
   hostage until the next line arrives, and a job that exits while the
   piped prompt idles would stay unreported until the human types. */
static int
read_piped_line (char *buffer, size_t capacity)
{
  for (;;)
    {
      struct pollfd descriptor = { STDIN_FILENO, POLLIN, 0 };
      int timeout = idle_hook != NULL ? 500 : -1;
      int ready;
      ssize_t got;

      if (input_stash_discard)
        {
          /* The oversized line already returned its truncated head; the
             rest of it goes to the pile until its newline arrives. */
          char *newline = memchr (input_stash, '\n', input_stash_length);

          input_stash_length = newline == NULL ? 0
                               : input_stash_length - (size_t)(newline + 1 - input_stash);
          if (newline != NULL)
            {
              memmove (input_stash, newline + 1, input_stash_length);
              input_stash_discard = 0;
            }
          else if (!input_stash_eof)
            continue;
          return 0;
        }
      if (take_stash_line (buffer, capacity))
        return 0;
      if (input_stash_length == sizeof (input_stash))
        {
          /* A full stash with no newline is one oversized line: hand back
             the head truncated, then drop the rest like the overflow
             drain of a bounded read. */
          size_t length = capacity - 1;

          if (length > input_stash_length)
            length = input_stash_length;
          memcpy (buffer, input_stash, length);
          buffer[length] = 0;
          strip_leading_escapes (buffer);
          input_stash_length = 0;
          input_stash_discard = 1;
          return 0;
        }
      if (input_stash_eof)
        {
          size_t length = input_stash_length;

          if (length == 0)
            return -1;
          /* A final line the writer never newline-terminated still
             counts, the way a last fgets would return it. */
          if (length >= capacity)
            length = capacity - 1;
          memcpy (buffer, input_stash, length);
          buffer[length] = 0;
          input_stash_length = 0;
          strip_leading_escapes (buffer);
          return 0;
        }
      ready = poll (&descriptor, 1, timeout);
      if (ready < 0)
        {
          /* Without SA_RESTART, a SIGINT or SIGTERM lands as EINTR —
             only those two have handlers here — and the blocking read
             this replaced failed the same way, letting the caller's
             idle-exit check turn the signal into leaving. */
          return -1;
        }
      if (ready == 0)
        {
          idle_hook ();
          continue;
        }
      got = read (STDIN_FILENO, input_stash + input_stash_length,
                  sizeof (input_stash) - input_stash_length);
      if (got < 0)
        return -1;
      if (got == 0)
        {
          input_stash_eof = 1;
          continue;
        }
      input_stash_length += (size_t)got;
    }
}

static int
read_line (const char *prompt, char *buffer, size_t capacity)
{
  if (prompt != NULL && prompt[0] != 0)
    print_formatted ("%s\n", prompt);
  return read_piped_line (buffer, capacity);
}

int
steering_multiline_keys_active (void)
{
  /* The TUI drives ai through a pipe and piped prompts keep the
     empty-line convention; only a real terminal can tell C-J (newline)
     apart from Enter (submit). */
  return isatty (STDIN_FILENO);
}

int
steering_read_multiline (const char *prompt, const char *continuation_prompt, char *buffer, size_t capacity)
{
  char line[MAX_LINE];
  size_t length = 0;

  if (steering_multiline_keys_active ())
    return editor_read (prompt, continuation_prompt, buffer, capacity);
  buffer[0] = 0;
  for (;;)
    {
      if (read_line (length == 0 ? prompt : continuation_prompt, line, sizeof (line)) < 0)
        return -1;
      if (line[0] == 0)
        break;
      if (length + strlen (line) + 2 >= capacity)
        {
          print_formatted ("error: input is too long\n");
          return -1;
        }
      if (length != 0)
        buffer[length++] = '\n';
      memcpy (buffer + length, line, strlen (line) + 1);
      length += strlen (line);
    }
  return 0;
}

int
steering_read_interactive_line (const char *prompt, char *buffer, size_t capacity)
{
  size_t length;
  FILE *terminal = stdin;
  int from_tty = 0;

  if (one_shot && !isatty (STDIN_FILENO))
    {
      terminal = fopen ("/dev/tty", "r");
      if (terminal == NULL)
        {
          print_formatted ("error: command approval needs /dev/tty when stdin is piped\n");
          return -1;
        }
      from_tty = 1;
    }
  /* Terminal answers type on the prompt line like the multiline reader;
     piped consumers (the TUI) match whole prompt lines instead. */
  if (isatty (STDIN_FILENO) || (from_tty && isatty (STDOUT_FILENO)))
    print_formatted ("%s", prompt);
  else
    print_formatted ("%s\n", prompt);
  if (from_tty || isatty (STDIN_FILENO))
    {
      /* A real terminal keeps the plain blocking fgets: canonical mode
         owns the line editing, and nothing polls this prompt. */
      if (fgets (buffer, (int)capacity, terminal) == NULL)
        {
          if (from_tty)
            fclose (terminal);
          return -1;
        }
      length = strlen (buffer);
      if (length > 0 && buffer[length - 1] == '\n')
        buffer[length - 1] = 0;
      else
        {
          int character;

          while ((character = getc (terminal)) != EOF && character != '\n')
            ;
        }
      if (from_tty)
        fclose (terminal);
      strip_leading_escapes (buffer);
      return 0;
    }
  /* Piped answers ride the same stash the prompt reader drains, so one
     writer's submission is consumed in order whether the lines between
     the prompts go to this reader or that one. */
  return read_piped_line (buffer, capacity);
}

int
steering_read_interactive_multiline (const char *prompt, const char *continuation_prompt, char *buffer,
                                     size_t capacity)
{
  FILE *terminal;
  size_t length = 0;

  buffer[0] = 0;
  if (isatty (STDIN_FILENO) || !one_shot)
    return steering_read_multiline (prompt, continuation_prompt, buffer, capacity);
  terminal = fopen ("/dev/tty", "r");
  if (terminal == NULL)
    {
      print_formatted ("error: interactive steering needs /dev/tty when stdin is piped\n");
      return -1;
    }
  if (isatty (STDOUT_FILENO))
    print_formatted ("%s", prompt);
  else
    print_formatted ("%s\n", prompt);
  for (;;)
    {
      char line[MAX_LINE];

      if (fgets (line, sizeof (line), terminal) == NULL)
        break;
      line[strcspn (line, "\n")] = 0;
      if (line[0] == 0)
        {
          fclose (terminal);
          return 0;
        }
      if (length + strlen (line) + 2 >= capacity)
        {
          print_formatted ("error: input is too long\n");
          fclose (terminal);
          return -1;
        }
      if (length != 0)
        buffer[length++] = '\n';
      memcpy (buffer + length, line, strlen (line) + 1);
      length += strlen (line);
      print_formatted ("%s\n", continuation_prompt);
    }
  fclose (terminal);
  return length == 0 ? -1 : 0;
}
