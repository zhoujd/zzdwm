/* SPDX-License-Identifier: GPL-3.0-or-later */

/* Read-only pager behind `ai viewer FILE`, extracted from editor.c so
   the editor and the view share no private state. */

#define _XOPEN_SOURCE 600

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "def.h"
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

/* Signal handler: record the interruption; the main loop does all
   terminal work. */
static void
viewer_on_signal (int signal_number)
{
  (void)signal_number;
  viewer_interrupted = 1;
}

/* --- built-in pager: ai viewer FILE ------------------------------- */

/* One terminal row of the file view: the byte offset where the row
   starts and its display width in cells, both measured after
   soft-wrapping the hard line to the terminal width. */
typedef struct
{
  size_t offset;
  size_t width;
} ViewRow;

/* The full rendering state of one view: the loaded text, the
   precomputed rows, the terminal geometry, and which row sits at the
   screen top. */
typedef struct
{
  const char *text;
  size_t length;
  ViewRow *rows;
  size_t row_count;
  size_t top_row;
  size_t columns;
  size_t rows_visible;
} ViewPage;

/* Read all of FILE DESCRIPTOR into a NUL-terminated heap block and
   return it with its byte length, or NULL on failure. */
static char *
view_read_file (int file_descriptor, size_t *length)
{
  size_t capacity = 8192;
  size_t used = 0;
  char *text = malloc (capacity);

  if (text == NULL)
    return NULL;
  for (;;)
    {
      ssize_t got;

      if (used + 1 >= capacity)
        {
          char *grown;

          capacity *= 2;
          grown = realloc (text, capacity);
          if (grown == NULL)
            {
              free (text);
              return NULL;
            }
          text = grown;
        }
      got = read (file_descriptor, text + used, capacity - used - 1);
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
  return text;
}

/* The terminal width in cells, like the editor renderer uses. */
static size_t
view_columns (void)
{
  struct winsize size;

  if (ioctl (STDIN_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0)
    return (size_t)size.ws_col;
  return 80;
}

/* The terminal height in rows, at least one. */
static size_t
view_rows_visible (void)
{
  struct winsize size;

  if (ioctl (STDIN_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_row > 0)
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

/* Repaint the screen: one terminal row per display row from the top of
   the view, each truncated to the view width, with an inverse status
   line on the final terminal row. */
static void
view_render (const ViewPage *page)
{
  char scratch[64];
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
  snprintf (scratch, sizeof (scratch), " %zu / %zu lines  [q] quit ",
            page->top_row + 1, page->row_count);
  write_all (STDOUT_FILENO, scratch, strlen (scratch));
  write_all (STDOUT_FILENO, "\x1b[0m\x1b[K", 7);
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

/* Print the `ai viewer` usage summary to STREAM: the one-argument
   command line, the self-describing options, and the paging keys. */

void
viewer_usage (FILE *stream)
{
  fprintf (stream, "Usage: ai viewer FILE\n"
                   "\n"
                   "Page FILE read-only in the terminal; \"-\" pages standard\n"
                   "input instead.\n"
                   "\n"
                   "Options:\n"
                   "--help               shows this list\n"
                   "--version            shows version information\n"
                   "\n"
                   "Keys:\n"
                   "j / C-N / Enter / Down   scroll one line down\n"
                   "k / C-P / y / Up         scroll one line up\n"
                   "Space / f / C-F / PgDn   scroll one page down\n"
                   "b / C-B / PgUp           scroll one page up\n"
                   "d / u                    scroll half a page down or up\n"
                   "g / < / Home             jump to the first line\n"
                   "G / > / End              jump to the last line\n"
                   "q / Esc / C-C            quit (status 0, or 130 on C-C)\n");
}

/* The `ai viewer FILE` entry point: page FILE read-only in the
   terminal with the built-in pager, or hand it to the AI_PAGER command
   instead when that environment variable is set. The keys follow less:
   one line down with j, Enter, C-N or Down and up with k, y, C-P or
   Up; one page with Space, f, C-F or PageDown and back with b, C-B or
   PageUp; half a page with d, C-D or u, C-U; jumps with g or < and G
   or >, Home and End; q, Esc or C-C quits (status 0, or 130 on C-C).
   "-" pages standard input. */
int
viewer_main (int argc, char **argv)
{
  struct sigaction action;
  struct termios original_terminal;
  char *text;
  size_t length;
  ViewPage page;
  int restored = 0;
  int entered_alternate = 0;
  int status = 0;
  int file_descriptor;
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
  custom_pager = getenv ("AI_PAGER");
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
  text = view_read_file (file_descriptor, &length);
  if (file_descriptor != STDIN_FILENO)
    close (file_descriptor);
  if (text == NULL)
    {
      fprintf (stderr, "error: cannot read %s\n", path);
      return 1;
    }
  if (!isatty (STDIN_FILENO) || !isatty (STDOUT_FILENO))
    {
      write_all (STDOUT_FILENO, text, length);
      free (text);
      return 0;
    }

  memset (&page, 0, sizeof (page));
  page.text = text;
  page.length = length;
  page.columns = view_columns ();
  page.rows_visible = view_rows_visible ();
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
  if (tcgetattr (STDIN_FILENO, &original_terminal) == 0)
    {
      struct termios raw_terminal = original_terminal;

      raw_terminal.c_lflag &= ~(ECHO | ICANON);
      raw_terminal.c_cc[VMIN] = 1;
      raw_terminal.c_cc[VTIME] = 0;
      if (tcsetattr (STDIN_FILENO, TCSANOW, &raw_terminal) == 0)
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
      ssize_t got = read (STDIN_FILENO, keys, sizeof (keys));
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
    }

  if (entered_alternate)
    write_all (STDOUT_FILENO, "\x1b[?1049l", 8);
  if (restored)
    tcsetattr (STDIN_FILENO, TCSANOW, &original_terminal);
  if (viewer_interrupted)
    status = 130;
  free (page.rows);
  free (text);
  return status;
}
