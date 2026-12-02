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

static int
read_line (const char *prompt, char *buffer, size_t capacity)
{
  size_t length;
  int character;

  if (prompt != NULL && prompt[0] != 0)
    print_formatted ("%s\n", prompt);
  if (idle_hook != NULL)
    {
      /* Sleeping in fgets holds every event hostage until the next line
         arrives: a job that exits while the piped prompt idles would
         stay unreported until the human types. Poll the pipe instead and
         give the registered hook each timeout — the reap it does prints
         the exit and the fresh [jobs] line while the prompt stays open. */
      for (;;)
        {
          struct pollfd descriptor = { STDIN_FILENO, POLLIN, 0 };
          int ready = poll (&descriptor, 1, 500);

          if (ready > 0)
            break;
          if (ready < 0 && errno != EINTR)
            return -1;
          idle_hook ();
        }
    }
  if (fgets (buffer, (int)capacity, stdin) == NULL)
    return -1;
  length = strlen (buffer);
  if (length > 0 && buffer[length - 1] == '\n')
    buffer[length - 1] = 0;
  else
    {
      while ((character = getchar ()) != EOF && character != '\n')
        ;
    }
  strip_leading_escapes (buffer);
  return 0;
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
  if (fgets (buffer, (int)capacity, terminal) == NULL)
    {
      if (from_tty)
        fclose (terminal);
      return -1;
    }
  if (from_tty)
    fclose (terminal);
  length = strlen (buffer);
  if (length > 0 && buffer[length - 1] == '\n')
    buffer[length - 1] = 0;
  else
    {
      int character;

      while ((character = getc (terminal)) != EOF && character != '\n')
        ;
    }
  strip_leading_escapes (buffer);
  return 0;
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
