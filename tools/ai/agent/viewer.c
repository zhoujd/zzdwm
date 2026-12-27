/* SPDX-License-Identifier: GPL-3.0-or-later */

/* Built-in read-only pager, extracted from editor.c: pages a file (or
   standard input for "-") with the editor's scrolling model, or hands
   the path to the AI_PAGER command when that environment is set. */

#define _XOPEN_SOURCE 600

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "def.h"
#include "config.h"
#include "utf.h"
#include "viewer.h"
#include "version.h"

/* Write DATA to FILE DESCRIPTOR, retrying partial writes and EINTR;
   return -1 on failure. */

static int
write_all (int file_descriptor, const char *data, size_t length)
{
  while (length > 0)
    {
      ssize_t written = write (file_descriptor, data, length);

      if (written < 0 && errno == EINTR)
        continue;
      if (written <= 0)
        return -1;
      data += written;
      length -= (size_t)written;
    }
  return 0;
}

/* Set when SIGINT or SIGTERM arrives, so the view loop unwinds and
   restores the terminal before exiting. */
static volatile sig_atomic_t viewer_interrupted = 0;

/* Set only by SIGINT, so follow mode can tell C-C — which stops the
   follow but leaves the view running, like less — from SIGTERM, which
   ends the view. */
static volatile sig_atomic_t viewer_sigint = 0;

/* Signal handler: record the interruption; the main loop does all
   terminal work. */
static void
viewer_on_signal (int signal_number)
{
  viewer_interrupted = 1;
  if (signal_number == SIGINT)
    viewer_sigint = 1;
}

/* One terminal row of the file view: the byte offset where the row
   starts and its display width in cells, both measured after
   soft-wrapping the hard line to the terminal width. */
typedef struct
{
  size_t offset;
  size_t width;
} ViewRow;

/* The full rendering state of one view: the loaded text, the
   precomputed rows, the terminal geometry, which row sits at the
   screen top, and the transient status-line message. */
typedef struct
{
  const char *text;
  size_t length;
  ViewRow *rows;
  size_t row_count;
  size_t top_row;
  size_t columns;
  size_t rows_visible;
  char message[96];
} ViewPage;

/* Read all of FILE DESCRIPTOR into a NUL-terminated heap block and
   return it with its byte length and heap CAPACITY, or NULL on
   failure; the capacity lets follow mode append to the block. */
static char *
view_read_file (int file_descriptor, size_t *length, size_t *capacity)
{
  size_t capacity_value = 8192;
  size_t used = 0;
  char *text = malloc (capacity_value);

  if (text == NULL)
    return NULL;
  for (;;)
    {
      ssize_t got;

      if (used + 1 >= capacity_value)
        {
          char *grown;

          capacity_value *= 2;
          grown = realloc (text, capacity_value);
          if (grown == NULL)
            {
              free (text);
              return NULL;
            }
          text = grown;
        }
      got = read (file_descriptor, text + used, capacity_value - used - 1);
      if (got < 0)
        {
          if (errno == EINTR)
            continue;
          free (text);
          return NULL;
        }
      if (got == 0)
        break;
      used += (size_t)got;
    }
  text[used] = '\0';
  *length = used;
  *capacity = capacity_value;
  return text;
}

/* The terminal width in cells of the controlling terminal TTY, like
   the editor renderer uses. */
static size_t
view_columns (int tty)
{
  struct winsize size;

  if (ioctl (tty, TIOCGWINSZ, &size) == 0 && size.ws_col > 0)
    return (size_t)size.ws_col;
  return 80;
}

/* The terminal height in rows of TTY, at least one. */
static size_t
view_rows_visible (int tty)
{
  struct winsize size;

  if (ioctl (tty, TIOCGWINSZ, &size) == 0 && size.ws_row > 0)
    return (size_t)size.ws_row;
  return 24;
}

/* Split TEXT into display rows: one entry per soft-wrapped line
   segment, each truncated to COLUMNS display cells. Returns the heap
   row array and sets ROW_COUNT, or NULL on failure. */
static ViewRow *
view_split_rows (const char *text, size_t length, size_t columns,
                 size_t *row_count)
{
  ViewRow *rows = NULL;
  size_t capacity = 0;
  size_t count = 0;
  size_t index = 0;

  while (index <= length)
    {
      size_t line_end = index;
      size_t line_cells = 0;
      size_t line_start = index;

      while (line_end < length && text[line_end] != '\n')
        {
          Rune rune;
          int rune_length = chartorune (&rune, (char *)text + line_end);
          int rune_width = runewidth (rune);

          if (rune_length <= 0)
            rune_length = 1;
          if (rune_width < 0)
            rune_width = 0;
          if (line_cells != 0 && line_cells + (size_t)rune_width > columns)
            {
              if (count == capacity)
                {
                  capacity = capacity == 0 ? 256 : capacity * 2;
                  rows = realloc (rows, capacity * sizeof (*rows));
                  if (rows == NULL)
                    goto fail;
                }
              rows[count].offset = line_start;
              rows[count].width = line_cells;
              count += 1;
              line_start = line_end;
              line_cells = 0;
              continue;
            }
          line_cells += (size_t)rune_width;
          line_end += (size_t)rune_length;
        }
      if (count == capacity)
        {
          capacity = capacity == 0 ? 256 : capacity * 2;
          rows = realloc (rows, capacity * sizeof (*rows));
          if (rows == NULL)
            goto fail;
        }
      rows[count].offset = line_start;
      rows[count].width = line_cells;
      count += 1;
      if (line_end >= length
          || (line_end + 1 == length && text[line_end] == '\n'))
        break;
      index = line_end + 1;
    }
  *row_count = count;
  return rows;

fail:
  free (rows);
  return NULL;
}

/* Move the top row by AMOUNT rows, clamped so the view never scrolls
   above the first row or past a full final page. */
static void
view_scroll (ViewPage *page, long amount)
{
  long limit = (long)page->row_count - (long)(page->rows_visible - 1);
  long target = (long)page->top_row + amount;

  if (limit < 0)
    limit = 0;
  if (target < 0)
    target = 0;
  if (target > limit)
    target = limit;
  page->top_row = (size_t)target;
}

/* Move the top row back to the start of the hard line containing it,
   so scrolls land on real line boundaries. */
static void
view_scroll_to_line (ViewPage *page)
{
  size_t row = page->top_row;

  while (row != 0
         && !(page->rows[row].offset == 0
              || page->text[page->rows[row].offset - 1] == '\n'))
    row -= 1;
  page->top_row = row;
}

/* Count the hard lines in the view: display rows that begin a hard
   line, which is the first row and every row right after a newline. */
static size_t
view_line_count (const ViewPage *page)
{
  size_t lines = 0;
  size_t row;

  for (row = 0; row < page->row_count; row += 1)
    if (row == 0 || page->text[page->rows[row].offset - 1] == '\n')
      lines += 1;
  return lines;
}

/* The first display row of the LINE-th hard line (1-based); the count
   check belongs to the caller, so LINE is expected in range. */
static size_t
view_row_of_line (const ViewPage *page, size_t line)
{
  size_t current = 0;
  size_t row;

  for (row = 0; row < page->row_count; row += 1)
    if (row == 0 || page->text[page->rows[row].offset - 1] == '\n')
      {
        current += 1;
        if (current == line)
          return row;
      }
  return page->top_row;
}

/* Whether the hard line from START to END contains PATTERN; FOLD makes
   the comparison case-insensitive. */
static int
view_line_matches (const ViewPage *page, size_t start, size_t end,
                   const char *pattern, int fold)
{
  size_t line_length = end - start;
  size_t pattern_length = strlen (pattern);
  size_t at;
  size_t index;

  if (pattern_length == 0 || pattern_length > line_length)
    return 0;
  for (at = 0; at + pattern_length <= line_length; at += 1)
    {
      for (index = 0; index < pattern_length; index += 1)
        {
          char left = page->text[start + at + index];
          char right = pattern[index];

          if (fold)
            {
              left = (char)tolower ((unsigned char)left);
              right = (char)tolower ((unsigned char)right);
            }
          if (left != right)
            break;
        }
      if (index == pattern_length)
        return 1;
    }
  return 0;
}

/* Search for PATTERN from the hard line at the screen top: forward,
   or backward when BACKWARD, skipping the top line itself. The
   comparison folds case unless the pattern holds an uppercase letter,
   like less. Jumps to the first matching hard line and returns 1, or
   returns 0 when nothing matches. */
static int
view_search (ViewPage *page, const char *pattern, int backward)
{
  int fold = 1;
  int found = 0;
  size_t top_line = 0;
  size_t match_row = 0;
  size_t line_number = 0;
  size_t row;
  const char *eye;

  for (eye = pattern; *eye != '\0'; eye += 1)
    if (*eye >= 'A' && *eye <= 'Z')
      {
        fold = 0;
        break;
      }
  for (row = 0; row <= page->top_row && row < page->row_count; row += 1)
    if (row == 0 || page->text[page->rows[row].offset - 1] == '\n')
      top_line += 1;
  for (row = 0; row < page->row_count; row += 1)
    {
      size_t start;
      size_t end;

      if (!(row == 0 || page->text[page->rows[row].offset - 1] == '\n'))
        continue;
      line_number += 1;
      if (line_number == top_line)
        continue;
      start = page->rows[row].offset;
      end = start;
      while (end < page->length && page->text[end] != '\n')
        end += 1;
      if (!view_line_matches (page, start, end, pattern, fold))
        continue;
      if (backward)
        {
          /* The ascending pass keeps the nearest line above the top. */
          if (line_number < top_line)
            {
              match_row = row;
              found = 1;
            }
        }
      else if (line_number > top_line && !found)
        {
          match_row = row;
          found = 1;
        }
    }
  if (!found)
    return 0;
  page->top_row = match_row;
  return 1;
}

/* Write the buffer to PATH, truncating whatever is there; return 0 on
   success and -1 on failure. */
static int
view_save_buffer (const ViewPage *page, const char *path)
{
  int file_descriptor = open (path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  int result;

  if (file_descriptor < 0)
    return -1;
  result = write_all (file_descriptor, page->text, page->length) == 0
    ? close (file_descriptor) : (close (file_descriptor), -1);
  return result;
}

/* Draw the prompt line over the status row: PROMPT then the LENGTH
   bytes of BUFFER in inverse video, tail erased. The draw is bounded by
   the live prompt length, never by a terminator: the buffer's first
   draw happens before any typed key has written one, so a strlen would
   read uninitialized stack bytes into the prompt. */
static void
view_draw_prompt (const ViewPage *page, const char *prompt,
                  const char *buffer, size_t length)
{
  char scratch[32];

  snprintf (scratch, sizeof (scratch), "\x1b[%zu;1H", page->rows_visible);
  write_all (STDOUT_FILENO, scratch, strlen (scratch));
  write_all (STDOUT_FILENO, "\r\x1b[7m", 5);
  write_all (STDOUT_FILENO, prompt, strlen (prompt));
  write_all (STDOUT_FILENO, buffer, length);
  write_all (STDOUT_FILENO, "\x1b[0m\x1b[K", 7);
}

/* Repaint the screen: one terminal row per display row from the top of
   the view, each truncated to the view width, with an inverse status
   line on the final terminal row. */
static void
view_render (const ViewPage *page)
{
  char scratch[128];
  size_t content_rows;
  size_t row;

  if (page->rows_visible == 0)
    return;
  content_rows = page->rows_visible - 1;
  /* Every repaint redraws from the home position; without this, the
     second render lands below the status line of the first. */
  write_all (STDOUT_FILENO, "\x1b[H", 3);
  for (row = 0; row < content_rows; row += 1)
    {
      size_t index = page->top_row + row;

      if (row != 0)
        write_all (STDOUT_FILENO, "\n\r", 2);
      else
        write_all (STDOUT_FILENO, "\r", 1);
      if (index < page->row_count)
        {
          size_t offset = page->rows[index].offset;
          size_t cells = 0;

          while (offset < page->length && page->text[offset] != '\n'
                 && cells < page->columns)
            {
              Rune rune;
              int rune_length = chartorune (&rune, (char *)page->text + offset);
              int rune_width = runewidth (rune);

              if (rune_length <= 0)
                rune_length = 1;
              if (cells + (size_t)rune_width > page->columns)
                break;
              write_all (STDOUT_FILENO, page->text + offset,
                         (size_t)rune_length);
              cells += (size_t)rune_width;
              offset += (size_t)rune_length;
            }
          write_all (STDOUT_FILENO, "\x1b[K", 3);
        }
      else
        write_all (STDOUT_FILENO, "\x1b[K", 3);
    }
  write_all (STDOUT_FILENO, "\n\r\x1b[7m", 6);
  if (page->message[0] != '\0')
    snprintf (scratch, sizeof (scratch), " %s ", page->message);
  else
    snprintf (scratch, sizeof (scratch), " %zu / %zu lines  [q] quit ",
              page->top_row + 1, page->row_count);
  write_all (STDOUT_FILENO, scratch, strlen (scratch));
  write_all (STDOUT_FILENO, "\x1b[0m\x1b[K", 7);
}

/* Read whatever was appended to FILE DESCRIPTOR since the view loaded
   it (or reload from the start after a truncate), append the bytes to
   the heap TEXT and re-split the rows; return 1 when the view grew,
   0 when nothing changed, -1 on failure. */
static int
view_follow_read (ViewPage *page, char **text, size_t *capacity,
                  int file_descriptor)
{
  off_t end = lseek (file_descriptor, 0, SEEK_END);
  size_t from;
  size_t cursor;
  size_t want;

  if (end < 0)
    return -1;
  if ((size_t)end == page->length)
    return 0;
  from = (size_t)end < page->length ? 0 : page->length;
  while ((size_t)end + 1 > *capacity)
    {
      char *grown;

      *capacity = *capacity == 0 ? 8192 : *capacity * 2;
      grown = realloc (*text, *capacity);
      if (grown == NULL)
        return -1;
      *text = grown;
    }
  cursor = from;
  want = (size_t)end - from;
  while (want > 0)
    {
      ssize_t got = pread (file_descriptor, *text + cursor, want,
                           (off_t)cursor);

      if (got < 0)
        {
          if (errno == EINTR)
            continue;
          return -1;
        }
      cursor += (size_t)got;
      want -= (size_t)got;
    }
  (*text)[end] = '\0';
  page->text = *text;
  page->length = (size_t)end;
  free (page->rows);
  page->rows = view_split_rows (page->text, page->length, page->columns,
                                &page->row_count);
  return page->rows == NULL ? -1 : 1;
}

/* Follow PATH like less's F: park on the last line and keep reading as
   the file grows, repainting on every change, until a key arrives (any
   key stops the follow, q quits, C-C just stops following) or SIGTERM
   ends the view. Keys arrive on TTY, which need not be standard input.
   Return 1 when the view should quit, 0 when it should keep paging. */
static int
view_follow_loop (ViewPage *page, char **text, size_t *capacity,
                  int tty, const char *path)
{
  int file_descriptor = open (path, O_RDONLY);
  int quit = 0;

  if (file_descriptor < 0)
    {
      snprintf (page->message, sizeof (page->message),
                "cannot follow %.60s", path);
      return 0;
    }
  view_scroll (page, (long)page->row_count);
  view_render (page);
  while (!quit)
    {
      fd_set pending;
      struct timeval timeout = { 0, 500000 };
      int ready;

      /* SIGINT also set viewer_interrupted; C-C stops the follow and
         both flags come back down, leaving the view running. SIGTERM
         leaves viewer_interrupted set, so the main loop exits. */
      if (viewer_sigint)
        {
          viewer_sigint = 0;
          viewer_interrupted = 0;
          break;
        }
      if (viewer_interrupted)
        break;
      FD_ZERO (&pending);
      FD_SET (tty, &pending);
      ready = select (tty + 1, &pending, NULL, NULL, &timeout);
      if (ready < 0)
        {
          if (errno == EINTR)
            continue;
          break;
        }
      if (ready > 0)
        {
          char keys[64];
          ssize_t got = read (STDIN_FILENO, keys, sizeof (keys));
          ssize_t index;

          for (index = 0; got > 0 && index < got; index += 1)
            if (keys[index] == 'q' || keys[index] == 'Q')
              {
                quit = 1;
                break;
              }
          continue;             /* any key stops the follow */
        }
      {
        int grew = view_follow_read (page, text, capacity, file_descriptor);

        if (grew < 0)
          {
            snprintf (page->message, sizeof (page->message),
                      "out of memory");
            break;
          }
        if (grew > 0)
          {
            view_scroll (page, (long)page->row_count);
            view_render (page);
          }
      }
    }
  close (file_descriptor);
  return quit;
}

/* Run COMMAND as an external pager over PATH and wait for it; map the
   child status to an editor exit status. */
static int
view_run_external_pager (const char *command, const char *path)
{
  pid_t child = fork ();
  int status = 0;

  if (child < 0)
    return 1;
  if (child == 0)
    {
      execlp (command, command, path, (char *)NULL);
      _exit (127);
    }
  while (waitpid (child, &status, 0) < 0)
    {
      if (errno != EINTR)
        return 1;
    }
  if (WIFEXITED (status))
    return WEXITSTATUS (status);
  return 130;
}

/* The key list, shared by the usage summary and the in-view help
   screen so the two can never disagree. */
static const char *const viewer_keys[] = {
  "Keys:",
  "j / C-N / Enter / Down  scroll one line down",
  "k / C-P / y / Up        scroll one line up",
  "Space / f / C-F / PgDn  scroll one page down",
  "b / C-B / PgUp          scroll one page up",
  "d / u                   scroll half a page down or up",
  "g / < / Home            jump to the first line",
  "G / > / End             jump to the last line",
  "q / Esc / C-C           quit (status 0, or 130 on C-C)",
  "s                       save buffer to a log file",
  ":                       command prompt (:q, :g, :G, :<number>)",
  "/                       search forward (n / N for next / prev)",
  "F                       follow output (C-C to stop following)",
  "C-L / r                 redraw screen",
  "h / ?                   show this help",
};

#define VIEWER_KEY_COUNT \
  (sizeof (viewer_keys) / sizeof (viewer_keys[0]))

/* Draw the in-view help screen: the key list over the cleared screen
   and the return hint, like less's h. */
static void
view_render_help (void)
{
  size_t index;

  write_all (STDOUT_FILENO, "\x1b[2J\x1b[H", 8);
  for (index = 0; index < VIEWER_KEY_COUNT; index += 1)
    {
      write_all (STDOUT_FILENO, viewer_keys[index],
                 strlen (viewer_keys[index]));
      write_all (STDOUT_FILENO, "\n", 1);
    }
  write_all (STDOUT_FILENO, "\npress any key to return to the view\n", 37);
}

/* Print the `ai viewer` usage summary to STREAM: the one-argument
   command line, the self-describing options, and the paging keys. */

void
viewer_usage (FILE *stream)
{
  size_t index;

  fprintf (stream, "Usage: ai viewer FILE\n"
                   "\n"
                   "Page FILE read-only in the terminal; \"-\" pages standard\n"
                   "input instead.\n"
                   "\n"
                   "Options:\n"
                   "--help                  shows this list\n"
                   "--version               shows version information\n"
                   "\n");
  for (index = 0; index < VIEWER_KEY_COUNT; index += 1)
    fprintf (stream, "%s\n", viewer_keys[index]);
}

/* The `ai viewer FILE` entry point: page FILE read-only in the
   terminal with the built-in pager, or hand it to the AI_PAGER command
   instead when that environment variable or the settings-file env
   entry is set. The keys follow less:
   one line down with j, Enter, C-N or Down and up with k, y, C-P or
   Up; one page with Space, f, C-F or PageDown and back with b, C-B or
   PageUp; half a page with d, C-D or u, C-U; jumps with g or < and G
   or >, Home and End; q, Esc or C-C quits (status 0, or 130 on C-C).
   s saves the buffer to a log file and : opens a command prompt over
   the status line (:q, :g, :G, :<number>); / searches forward with n
   and N repeating the match, F follows the file as it grows, C-L or r
   redraws the screen, and h or ? shows the key help in the view.
   "-" pages standard input. */
int
viewer_main (int argc, char **argv)
{
  struct sigaction action;
  struct termios original_terminal;
  char *text;
  size_t length;
  size_t text_capacity = 0;
  ViewPage page;
  char prompt_buffer[280];
  char search_pattern[80];
  size_t prompt_length = 0;
  int have_search = 0;
  int restored = 0;
  int entered_alternate = 0;
  int prompting = 0;
  int helping = 0;
  int status = 0;
  int file_descriptor;
  int tty_fd = -1;
  int tty_opened = 0;
  const char *custom_pager;
  const char *path;

  if (argc != 2)
    {
      viewer_usage (stderr);
      return 2;
    }
  if (strcmp (argv[1], "--help") == 0 || strcmp (argv[1], "-h") == 0)
    {
      viewer_usage (stdout);
      return 0;
    }
  if (strcmp (argv[1], "--version") == 0)
    {
      fprintf (stdout,
               "ai viewer %s %s %s\n"
               "Copyright (C) 2026 The ai Contributors\n"
               "License GPLv3+: GNU GPL version 3 or later"
               " <https://gnu.org/licenses/gpl.html>\n"
               "This is free software: you are free to change and redistribute it.\n"
               "There is NO WARRANTY, to the extent permitted by the law.\n",
               VERSION, BUILD_DATE, BUILD_REVISION);
      return 0;
    }
  path = argv[1];
  /* The same config layer every other surface reads: the environment
     outranks ~/.ai/settings.json, whose env object may name AI_PAGER
     like any other known key. A malformed file is a hard error, not a
     silent fall-back to the built-in pager. */
  if (config_load () < 0)
    return 1;
  custom_pager = config_value ("AI_PAGER");
  if (custom_pager != NULL && *custom_pager != '\0')
    return view_run_external_pager (custom_pager, path);
  if (strcmp (path, "-") == 0)
    file_descriptor = STDIN_FILENO;
  else
    {
      file_descriptor = open (path, O_RDONLY);
      if (file_descriptor < 0)
        {
          fprintf (stderr, "error: cannot open %s\n", path);
          return 1;
        }
    }
  text = view_read_file (file_descriptor, &length, &text_capacity);
  if (file_descriptor != STDIN_FILENO)
    close (file_descriptor);
  if (text == NULL)
    {
      fprintf (stderr, "error: cannot read %s\n", path);
      return 1;
    }
  if (!isatty (STDOUT_FILENO))
    {
      write_all (STDOUT_FILENO, text, length);
      free (text);
      return 0;
    }

  /* The interactive view needs a terminal for keys and termios. With
     "-" the data stream already sits on standard input, so the keys
     come from the controlling terminal (/dev/tty) instead, like less;
     without any controlling terminal the view falls back to copying
     the buffer to standard output. */
  if (isatty (STDIN_FILENO))
    tty_fd = STDIN_FILENO;
  else
    {
      tty_fd = open ("/dev/tty", O_RDWR);
      if (tty_fd >= 0)
        tty_opened = 1;
    }
  if (tty_fd < 0)
    {
      write_all (STDOUT_FILENO, text, length);
      free (text);
      return 0;
    }

  memset (&page, 0, sizeof (page));
  page.text = text;
  page.length = length;
  page.columns = view_columns (tty_fd);
  page.rows_visible = view_rows_visible (tty_fd);
  page.rows = view_split_rows (text, length, page.columns, &page.row_count);
  if (page.rows == NULL)
    {
      free (text);
      fprintf (stderr, "error: out of memory\n");
      return 1;
    }

  memset (&action, 0, sizeof (action));
  action.sa_handler = viewer_on_signal;
  sigemptyset (&action.sa_mask);
  sigaction (SIGINT, &action, NULL);
  sigaction (SIGTERM, &action, NULL);
  viewer_interrupted = 0;
  if (tcgetattr (tty_fd, &original_terminal) == 0)
    {
      struct termios raw_terminal = original_terminal;

      raw_terminal.c_lflag &= ~(ECHO | ICANON);
      raw_terminal.c_cc[VMIN] = 1;
      raw_terminal.c_cc[VTIME] = 0;
      if (tcsetattr (tty_fd, TCSANOW, &raw_terminal) == 0)
        restored = 1;
    }

  /* The view draws on the alternate screen buffer, like less: the
     previous terminal content stays untouched in the primary buffer
     and comes back when the view leaves, so paging never litters the
     scrollback. The leave sequence rides the same exit path as the
     termios restore below. */
  if (write_all (STDOUT_FILENO, "\x1b[?1049h\x1b[2J\x1b[H", 15) == 0)
    entered_alternate = 1;
  view_render (&page);
  long half_page = page.rows_visible > 1
    ? (long)((page.rows_visible - 1) / 2) : 1;
  while (!viewer_interrupted)
    {
      /* Keys can arrive coalesced (key repeat, paste, one write from
         a driver), so every byte of the read is processed, not just
         the first; the screen repaints once per batch. */
      char keys[64];
      ssize_t got = read (tty_fd, keys, sizeof (keys));
      ssize_t index = 0;
      int changed = 0;
      int quit = 0;
      int quit_status = 0;

      if (got < 0)
        {
          if (errno == EINTR)
            continue;
          status = 1;
          break;
        }
      if (got == 0)
        break;
      while (index < got)
        {
          char key = keys[index];

          if (prompting)
            {
              /* The prompt owns the keys: printable input builds the
                 buffer, Backspace deletes, Enter runs it, Esc or C-C
                 cancels. Nothing scrolls while it is open. */
              if (key == '\x1b')
                {
                  if (index + 2 < got && keys[index + 1] == '[')
                    index += 3;   /* a sequence cancels as one unit */
                  else
                    index += 1;
                  prompting = 0;
                  changed = 1;
                  continue;
                }
              if (key == '\x03')
                {
                  prompting = 0;
                  changed = 1;
                  index += 1;
                  continue;
                }
              if (key == '\r' || key == '\n')
                {
                  prompt_buffer[prompt_length] = '\0';
                  if (prompting == 's')
                    {
                      if (prompt_length == 0)
                        snprintf (page.message, sizeof (page.message),
                                  "save cancelled");
                      else if (view_save_buffer (&page, prompt_buffer) == 0)
                        snprintf (page.message, sizeof (page.message),
                                  "saved to %.70s", prompt_buffer);
                      else
                        snprintf (page.message, sizeof (page.message),
                                  "save failed: %.66s", prompt_buffer);
                    }
                  else if (prompting == '/')
                    {
                      if (prompt_length == 0)
                        page.message[0] = '\0';
                      else
                        {
                          snprintf (search_pattern, sizeof (search_pattern),
                                    "%.70s", prompt_buffer);
                          have_search = 1;
                          if (view_search (&page, search_pattern, 0) == 0)
                            snprintf (page.message, sizeof (page.message),
                                      "pattern not found: %.60s",
                                      search_pattern);
                        }
                    }
                  else
                    {
                      int digits_only = prompt_length > 0;
                      size_t position;

                      for (position = 0; position < prompt_length && digits_only;
                           position += 1)
                        if (prompt_buffer[position] < '0'
                            || prompt_buffer[position] > '9')
                          digits_only = 0;
                      if (prompt_length == 0)
                        page.message[0] = '\0';
                      else if (digits_only)
                        {
                          /* :<number> jumps to that hard line. */
                          size_t total = view_line_count (&page);
                          unsigned long line_number
                            = strtoul (prompt_buffer, NULL, 10);

                          if (line_number == 0)
                            line_number = 1;
                          if (line_number > (unsigned long)total)
                            line_number = (unsigned long)total;
                          page.top_row = view_row_of_line (&page,
                                                           (size_t)line_number);
                        }
                      else if (prompt_length == 1 && prompt_buffer[0] == 'q')
                        {
                          quit = 1;
                          quit_status = 0;
                          break;
                        }
                      else if (prompt_length == 1 && prompt_buffer[0] == 'g')
                        page.top_row = 0;
                      else if (prompt_length == 1 && prompt_buffer[0] == 'G')
                        view_scroll (&page, (long)page.row_count);
                      else
                        snprintf (page.message, sizeof (page.message),
                                  "unknown command: %.60s", prompt_buffer);
                    }
                  prompting = 0;
                  changed = 1;
                  index += 1;
                  continue;
                }
              if ((key == '\x7f' || key == '\b') && prompt_length > 0)
                prompt_length -= 1;
              else if ((unsigned char) key >= 0x20 && (unsigned char) key != 0x7f
                       && prompt_length + 1 < sizeof (prompt_buffer))
                {
                  prompt_buffer[prompt_length] = key;
                  prompt_length += 1;
                }
              prompt_buffer[prompt_length] = '\0';
              index += 1;
              continue;
            }
          page.message[0] = '\0';
          if (key == 'q' || key == 'Q' || key == '\x03')
            {
              /* C-C means interrupted, like the signal path: the same
                 130 the view reports when ISIG turned the byte into
                 SIGINT before it ever reached this loop. */
              quit = 1;
              if (key == '\x03')
                quit_status = 130;
              break;
            }
          if (key == '\x1b')
            {
              if (index + 2 < got && keys[index + 1] == '[')
                {
                  char code = keys[index + 2];
                  int handled = 1;

                  if (code == 'A')
                    view_scroll (&page, -1);
                  else if (code == 'B')
                    view_scroll (&page, 1);
                  else if (code == 'H')
                    page.top_row = 0;
                  else if (code == 'F')
                    view_scroll (&page, (long)page.row_count);
                  else if ((code == '5' || code == '6') && index + 3 < got
                           && keys[index + 3] == '~')
                    {
                      view_scroll (&page, code == '5'
                                   ? -(long)(page.rows_visible - 1)
                                   : (long)(page.rows_visible - 1));
                      index += 1;
                    }
                  else
                    handled = 0;
                  index += 3;
                  if (handled)
                    changed = 1;
                  continue;
                }
              quit = 1;         /* bare escape, like the editor */
              break;
            }
          switch (key)
            {
            case 'j':
            case '\r':            /* Enter, like less */
            case '\n':            /* C-J */
            case '\x0e':          /* C-N, like the editor binding */
              view_scroll (&page, 1);
              changed = 1;
              break;
            case 'k':
            case 'y':             /* like less */
            case '\x10':          /* C-P, like the editor binding */
              view_scroll (&page, -1);
              changed = 1;
              break;
            case ' ':
            case 'f':             /* like less */
            case '\x06':          /* C-F, like the editor binding */
              view_scroll (&page, (long)(page.rows_visible - 1));
              changed = 1;
              break;
            case 'b':
            case '\x02':          /* C-B, like the editor binding */
              view_scroll (&page, -(long)(page.rows_visible - 1));
              changed = 1;
              break;
            case 'd':             /* half page down, like less */
            case '\x04':          /* C-D, like less */
              view_scroll (&page, half_page);
              changed = 1;
              break;
            case 'u':             /* half page up, like less */
            case '\x15':          /* C-U, like less */
              view_scroll (&page, -half_page);
              changed = 1;
              break;
            case 'g':
            case '<':             /* like less */
              page.top_row = 0;
              changed = 1;
              break;
            case 'G':
            case '>':             /* like less */
              view_scroll (&page, (long)page.row_count);
              changed = 1;
              break;
            case 's':
              prompting = 's';
              prompt_length = 0;
              break;
            case ':':
              prompting = ':';
              prompt_length = 0;
              break;
            case '/':
              prompting = '/';
              prompt_length = 0;
              break;
            case 'n':
              if (have_search)
                {
                  if (view_search (&page, search_pattern, 0) == 0)
                    snprintf (page.message, sizeof (page.message),
                              "pattern not found: %.60s", search_pattern);
                  changed = 1;
                }
              else
                snprintf (page.message, sizeof (page.message),
                          "no search pattern");
              break;
            case 'N':
              if (have_search)
                {
                  if (view_search (&page, search_pattern, 1) == 0)
                    snprintf (page.message, sizeof (page.message),
                              "pattern not found: %.60s", search_pattern);
                  changed = 1;
                }
              else
                snprintf (page.message, sizeof (page.message),
                          "no search pattern");
              break;
            case 'F':             /* follow the file as it grows, like less */
              if (strcmp (path, "-") == 0)
                snprintf (page.message, sizeof (page.message),
                          "cannot follow standard input");
              else if (view_follow_loop (&page, &text, &text_capacity, tty_fd,
                                         path) != 0)
                {
                  quit = 1;
                  quit_status = 0;
                }
              changed = 1;
              break;
            case '\x0c':          /* C-L, redraw the screen */
            case 'r':
              write_all (STDOUT_FILENO, "\x1b[2J", 4);
              changed = 1;
              break;
            case 'h':
            case '?':             /* the in-view help, like less */
              helping = 1;
              break;
            default:
              break;
            }
          index += 1;
        }
      if (quit)
        {
          status = quit_status;
          break;
        }
      if (changed)
        {
          view_scroll_to_line (&page);
          view_render (&page);
        }
      if (prompting)
        view_draw_prompt (&page,
                          prompting == 's' ? "save to: "
                          : prompting == '/' ? "/" : ":",
                          prompt_buffer, prompt_length);
      if (helping)
        {
          /* The help owns the screen until one key arrives; q, Esc and
             C-C quit from there too, like less, and anything else
             repaints the view over the cleared display. */
          view_render_help ();
          {
            char ignored[64];
            ssize_t taken = read (tty_fd, ignored, sizeof (ignored));
            ssize_t scan;

            for (scan = 0; taken > 0 && scan < taken; scan += 1)
              if (ignored[scan] == 'q' || ignored[scan] == 'Q'
                  || ignored[scan] == '\x1b' || ignored[scan] == '\x03')
                {
                  quit = 1;
                  if (ignored[scan] == '\x03')
                    quit_status = 130;
                  break;
                }
          }
          helping = 0;
          if (!quit)
            {
              write_all (STDOUT_FILENO, "\x1b[2J\x1b[H", 8);
              view_render (&page);
            }
        }
      if (quit)
        {
          status = quit_status;
          break;
        }
    }

  if (entered_alternate)
    write_all (STDOUT_FILENO, "\x1b[?1049l", 8);
  if (restored)
    tcsetattr (tty_fd, TCSANOW, &original_terminal);
  if (tty_opened)
    close (tty_fd);
  if (viewer_interrupted)
    status = 130;
  free (page.rows);
  free (text);
  return status;
}
