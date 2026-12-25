/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Multiline editor: a shared buffer model (used by the agent prompt on a
   terminal and by the TUI input window), the raw-mode terminal reader
   that renders it with ANSI cursor moves, and the standalone `editor`
   subcommand. */

#define _XOPEN_SOURCE 600

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>

#include "def.h"
#include "utf.h"

#include "editor.h"
#include "version.h"

/* --- shared buffer model ----------------------------------------- */

void
editor_init (EditorBuffer *editor, char *text, size_t capacity)
{
  editor->text = text;
  editor->capacity = capacity;
  editor->length = 0;
  editor->cursor = 0;
  if (capacity != 0)
    text[0] = 0;
}

size_t
editor_line_start (const EditorBuffer *editor, size_t position)
{
  while (position > 0 && editor->text[position - 1] != '\n')
    position--;
  return position;
}

size_t
editor_line_end (const EditorBuffer *editor, size_t position)
{
  while (position < editor->length && editor->text[position] != '\n')
    position++;
  return position;
}

/* Start of the rune that ends at `position`. */
size_t
editor_rune_start (const EditorBuffer *editor, size_t position)
{
  size_t index = 0;
  size_t last_start = 0;

  while (index < position)
    {
      Rune rune;
      int rune_length = chartorune (&rune, editor->text + index);

      last_start = index;
      index += (size_t)(rune_length > 0 ? rune_length : 1);
    }
  return last_start;
}

/* Where C-W would cut: back over trailing blanks, then the word itself,
   never past the start of the line. */
size_t
editor_word_start (const EditorBuffer *editor)
{
  size_t line_start = editor_line_start (editor, editor->cursor);
  size_t start = editor->cursor;

  while (start > line_start && editor->text[start - 1] == ' ')
    start = editor_rune_start (editor, start);
  while (start > line_start && editor->text[start - 1] != ' ')
    start = editor_rune_start (editor, start);
  return start;
}

/* Display width in terminal cells of `length` bytes of UTF-8 text. */
int
editor_span_width (const char *text, size_t length)
{
  size_t index = 0;
  int width = 0;

  while (index < length)
    {
      Rune rune;
      int rune_length = chartorune (&rune, (char *)text + index);
      int rune_width = runewidth (rune);
      width += rune_width;
      index += (size_t)(rune_length > 0 ? rune_length : 1);
    }
  return width;
}

void
editor_move_backward (EditorBuffer *editor)
{
  if (editor->cursor != 0)
    editor->cursor = editor_rune_start (editor, editor->cursor);
}

void
editor_move_forward (EditorBuffer *editor)
{
  if (editor->cursor < editor->length)
    {
      Rune rune;
      int rune_length = chartorune (&rune, editor->text + editor->cursor);

      editor->cursor += (size_t)(rune_length > 0 ? rune_length : 1);
    }
}

void
editor_move_line_start (EditorBuffer *editor)
{
  editor->cursor = editor_line_start (editor, editor->cursor);
}

void
editor_move_line_end (EditorBuffer *editor)
{
  editor->cursor = editor_line_end (editor, editor->cursor);
}

/* C-P: up one line, keeping the column when the line above is long
   enough; the column steps back to a rune boundary so multibyte text
   never splits a rune. */
void
editor_move_line_up (EditorBuffer *editor)
{
  size_t start;
  size_t end;
  size_t column;

  end = editor_line_start (editor, editor->cursor);
  if (end == 0)
    return;
  end--;
  start = editor_line_start (editor, end);
  column = editor->cursor - end - 1;
  if (column > end - start)
    column = end - start;
  while (column > 0 && ((unsigned char)editor->text[start + column] & 0xc0) == 0x80)
    column--;
  editor->cursor = start + column;
}

/* C-N: down one line with the same column rule. */
void
editor_move_line_down (EditorBuffer *editor)
{
  size_t end = editor_line_end (editor, editor->cursor);
  size_t next_end;
  size_t column;

  if (end >= editor->length)
    return;
  next_end = editor_line_end (editor, end + 1);
  column = editor->cursor - editor_line_start (editor, editor->cursor);
  if (column > next_end - end - 1)
    column = next_end - end - 1;
  while (column > 0 && ((unsigned char)editor->text[end + 1 + column] & 0xc0) == 0x80)
    column--;
  editor->cursor = end + 1 + column;
}

int
editor_insert (EditorBuffer *editor, const char *bytes, size_t length)
{
  if (length == 0 || editor->length + length >= editor->capacity)
    return -1;
  memmove (editor->text + editor->cursor + length, editor->text + editor->cursor,
           editor->length - editor->cursor);
  memcpy (editor->text + editor->cursor, bytes, length);
  editor->cursor += length;
  editor->length += length;
  editor->text[editor->length] = 0;
  return 0;
}

size_t
editor_delete_backward (EditorBuffer *editor)
{
  size_t start;
  size_t removed;

  if (editor->cursor == 0)
    return 0;
  start = editor_rune_start (editor, editor->cursor);
  removed = editor->cursor - start;
  memmove (editor->text + start, editor->text + editor->cursor, editor->length - editor->cursor);
  editor->length -= removed;
  editor->cursor = start;
  editor->text[editor->length] = 0;
  return removed;
}

size_t
editor_delete_forward (EditorBuffer *editor)
{
  Rune rune;
  int rune_length;
  size_t removed;

  if (editor->cursor >= editor->length)
    return 0;
  rune_length = chartorune (&rune, editor->text + editor->cursor);
  removed = (size_t)(rune_length > 0 ? rune_length : 1);
  memmove (editor->text + editor->cursor, editor->text + editor->cursor + removed,
           editor->length - editor->cursor - removed);
  editor->length -= removed;
  editor->text[editor->length] = 0;
  return removed;
}

size_t
editor_delete_word (EditorBuffer *editor)
{
  size_t start = editor_word_start (editor);
  size_t removed = editor->cursor - start;

  if (removed == 0)
    return 0;
  memmove (editor->text + start, editor->text + editor->cursor, editor->length - editor->cursor);
  editor->length -= removed;
  editor->cursor = start;
  editor->text[editor->length] = 0;
  return removed;
}

size_t
editor_kill_line_end (EditorBuffer *editor)
{
  size_t end = editor_line_end (editor, editor->cursor);
  size_t removed = end - editor->cursor;

  if (removed == 0)
    return 0;
  memmove (editor->text + editor->cursor, editor->text + end, editor->length - end);
  editor->length -= removed;
  editor->text[editor->length] = 0;
  return removed;
}

void
editor_clear (EditorBuffer *editor)
{
  editor->length = 0;
  editor->cursor = 0;
  editor->text[0] = 0;
}

/* --- terminal rendering ------------------------------------------ */

/* Prompts and editor errors go through the host's printer so it can
   colorize labels like [You]; the default writes them plainly. */
static void (*prompt_printer) (const char *text);

static int write_all (int file_descriptor, const char *data, size_t length);

void
editor_set_prompt_printer (void (*printer) (const char *text))
{
  prompt_printer = printer;
}

/* The host sets this so a pending SIGINT aborts the blocking read
   instead of being swallowed when it lands between the prompt draw and
   the input wait. */
static int (*interrupt_pending) (void);

void
editor_set_interrupt_checker (int (*checker) (void))
{
  interrupt_pending = checker;
}

static void
print_prompt (const char *text)
{
  if (prompt_printer != NULL)
    prompt_printer (text);
  else
    write_all (STDOUT_FILENO, text, strlen (text));
}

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

static void
write_repeated (const char *data, size_t count)
{
  while (count-- != 0)
    write_all (STDOUT_FILENO, data, 1);
}

/* Terminal width in cells: the terminal soft-wraps a long line at this
   edge, so the renderer mirrors the same break positions. */
static size_t
terminal_columns (void)
{
  struct winsize size;

  if (ioctl (STDIN_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0)
    return (size_t)size.ws_col;
  return 80;
}

/* The fixed rendering context of one read: the prompts, their display
   widths in cells, and the terminal width lines wrap at. */
typedef struct
{
  const char *prompt;
  const char *continuation;
  size_t columns;
  size_t prompt_width;
  size_t continuation_width;
} TerminalView;

/* Display cells of the prompt a line starts with: the input's first
   line gets the main prompt, later ones the continuation prompt. */
static size_t
line_prompt_width (const TerminalView *view, size_t line_start)
{
  return line_start == 0 ? view->prompt_width : view->continuation_width;
}

/* The visual geometry of one logical line, in absolute screen cells:
   the first visual row starts after the line's prompt, wrapped rows
   start at column 0, and every row wraps at the terminal width, so
   double-width runes count twice. A cursor that exactly fills a row
   sits at the next row's column 0 — where the terminal's pending wrap
   puts the next rune — so its column is always inside a row; `rows`
   counts content rows only. */
typedef struct
{
  size_t rows;
  size_t cells;
  size_t cursor_row;
  size_t cursor_column;
  size_t cursor_before;
  size_t end_row;
  size_t end_column;
} LineLayout;

/* True when the bytes at the start of `available` are a well-formed
   but incomplete UTF-8 prefix: a lead byte plus continuations, still
   short of the rune's full length. A terminal holds such a partial
   unprinted, so it occupies no cells yet. */
static int
assembling_rune (const char *text, size_t available)
{
  unsigned char lead = (unsigned char)text[0];
  size_t index;

  if (lead < 0xC2 || lead > 0xF4)
    return 0;
  for (index = 1; index < available; index++)
    if (((unsigned char)text[index] & 0xC0) != 0x80)
      return 0;
  return fullrune ((char *)text, (int)available) == 0;
}

static void
line_layout (const EditorBuffer *editor, size_t start, size_t end,
             size_t prompt_width, size_t columns, LineLayout *layout)
{
  size_t row = 0;
  size_t column = prompt_width;
  size_t cells = 0;
  size_t index = start;

  memset (layout, 0, sizeof (*layout));
  while (index < end)
    {
      Rune rune;
      int rune_length;
      int rune_width;
      size_t width;

      /* A multibyte rune still assembling at the line end takes no
         cell: measuring it as an error rune would wrap early and
         reflow while the terminal is mid-decode, one row off. The
         completing byte makes the full rune appear at once and the
         reflow then lands on the row the echo really left it on. */
      if (assembling_rune (editor->text + index, end - index))
        break;
      rune_length = chartorune (&rune, editor->text + index);
      rune_width = runewidth (rune);
      width = (size_t)rune_width;
      if (column + width > columns)
        {
          row++;
          column = 0;
        }
      if (index == editor->cursor)
        {
          layout->cursor_row = row;
          layout->cursor_column = column;
          layout->cursor_before = cells;
        }
      column += width;
      cells += width;
      index += (size_t)(rune_length > 0 ? rune_length : 1);
    }
  if (editor->cursor == end)
    {
      layout->cursor_row = row;
      layout->cursor_column = column;
      layout->cursor_before = cells;
    }
  if (layout->cursor_row == row && layout->cursor_column >= columns)
    {
      layout->cursor_row++;
      layout->cursor_column = 0;
    }
  layout->rows = row + 1;
  layout->cells = cells;
  layout->end_row = row;
  layout->end_column = column;
}

/* End geometry of the line the cursor ends on, kept current across
   edits: a plain rune appended at that end extends the geometry by
   one cell without walking the whole line, so streaming a long
   wrapped line stays linear instead of quadratic. The cache names the
   line by its byte range, and it applies only while the cursor sits
   at `end`, which every refresh keeps honest. */
typedef struct
{
  size_t start;
  size_t end;
  size_t width;
  size_t cells;
  size_t end_row;
  size_t end_column;
} AppendCache;

static void
refresh_append_cache (AppendCache *cache, size_t line_start, size_t line_end,
                      size_t width, const LineLayout *layout)
{
  cache->start = line_start;
  cache->end = line_end;
  cache->width = width;
  cache->cells = layout->cells;
  cache->end_row = layout->end_row;
  cache->end_column = layout->end_column;
}

/* The prompt as rendered on screen: separators like the leading newline
   of "\n[You]: " belong to the surrounding output, not to a reprint. */
static const char *
prompt_display (const char *prompt)
{
  if (prompt == NULL)
    return "";
  while (prompt[0] == '\n')
    prompt++;
  return prompt;
}

/* Move the physical cursor to a position of the input's visual grid:
   rows with CUU/CUD, then the column with CR and CUF. Every row of the
   input is already on screen, so a move never scrolls; `from_row` is
   the row the terminal's cursor is physically on. */
static void
emit_move (size_t from_row, size_t to_row, size_t to_column)
{
  char sequence[32];

  /* A one-row move goes out bare, as the plain arrow keys do, so
     multiplexers and tests read the familiar forms. */
  if (to_row < from_row)
    {
      if (from_row - to_row == 1)
        write_all (STDOUT_FILENO, "\033[A", 3);
      else
        {
          snprintf (sequence, sizeof (sequence), "\033[%zuA",
                    from_row - to_row);
          write_all (STDOUT_FILENO, sequence, strlen (sequence));
        }
    }
  else if (to_row > from_row)
    {
      if (to_row - from_row == 1)
        write_all (STDOUT_FILENO, "\033[B", 3);
      else
        {
          snprintf (sequence, sizeof (sequence), "\033[%zuB",
                    to_row - from_row);
          write_all (STDOUT_FILENO, sequence, strlen (sequence));
        }
    }
  write_all (STDOUT_FILENO, "\r", 1);
  if (to_column > 0)
    {
      snprintf (sequence, sizeof (sequence), "\033[%zuC", to_column);
      write_all (STDOUT_FILENO, sequence, strlen (sequence));
    }
}

/* An edit changed the current line's row count, so every line below it
   moved on screen: repaint this line and the ones under it, blank the
   rows a shorter input vacated, and park the cursor back at its visual
   position. The terminal's cursor is on `phys_row` of this line. */
static void
reflow_input (EditorBuffer *editor, const TerminalView *view,
              size_t line_start, const LineLayout *layout, size_t phys_row)
{
  size_t width = line_prompt_width (view, line_start);
  size_t index = line_start;
  size_t base = 0;
  size_t stop_row = 0;

  emit_move (phys_row, 0, width);
  for (;;)
    {
      size_t end = editor_line_end (editor, index);
      size_t line_width = index == line_start ? width : view->continuation_width;
      LineLayout line;

      write_all (STDOUT_FILENO, editor->text + index, end - index);
      line_layout (editor, index, end, line_width, view->columns, &line);
      /* Rows count from the current line's first row, so the parking
         move below stays in the caller's frame; a line that exactly
         fills its last row leaves the blank below one row further. */
      stop_row = base + line.end_row;
      if (line.end_column >= view->columns)
        stop_row++;
      /* Clear what this row and the ones under it held: a shorter
         line leaves stale cells past its new end, and the lines below
         shifted, so their old rows only go away by clearing. A row
         the text filled exactly keeps its last cell — the terminal
         clears from the cursor, and a pending cursor would sit on
         that cell. */
      if (line.end_column < view->columns)
        write_all (STDOUT_FILENO, "\033[J", 3);
      if (end >= editor->length)
        break;
      write_all (STDOUT_FILENO, "\r\n", 2);
      if (view->continuation != NULL)
        print_prompt (view->continuation);
      base += line.rows;
      index = end + 1;
    }
  /* One blank cell past the end, then clear to the bottom of the
     screen: the rows a shorter input vacated vanish, while a longer
     one has nothing below to clear. The input is the bottom-most
     content on screen, so the clear never touches other output. */
  write_all (STDOUT_FILENO, " ", 1);
  write_all (STDOUT_FILENO, "\033[J", 3);
  write_all (STDOUT_FILENO, "\r", 1);
  emit_move (stop_row, layout->cursor_row, layout->cursor_column);
}

/* Finish an edit of the current line: the line is rewritten from the
   new cursor, the cells the edit vacated are blanked, and the cursor
   parks at its visual position — or, when the edit changed the line's
   row count, the input below the line is repainted instead, because
   every row under it shifted. `old_cells` counts what the screen held
   between the new cursor and the line's old end. `echoed` says a
   printed rune already moved the terminal's cursor to the new
   position; `pending` says it sits wrap-pending one row above its
   logical row. Returns 1 when the cursor is left wrap-pending; the
   new line geometry lands in `result` when it is not NULL. */
static int
commit_line_edit (EditorBuffer *editor, const TerminalView *view,
                  size_t line_start, size_t line_end,
                  const LineLayout *old_layout, size_t old_cells,
                  int echoed, int pending, LineLayout *result)
{
  LineLayout layout;
  size_t width = line_prompt_width (view, line_start);

  line_layout (editor, line_start, line_end, width, view->columns, &layout);
  if (result != NULL)
    *result = layout;
  if (layout.rows != old_layout->rows)
    {
      size_t phys_row;

      if (echoed)
        {
          phys_row = layout.cursor_row;
          if (layout.cursor_column == 0 && layout.cursor_row > 0
              && editor->cursor == line_end)
            phys_row--;
        }
      else
        phys_row = old_layout->cursor_row - (pending ? 1 : 0);

      reflow_input (editor, view, line_start, &layout, phys_row);
      return 0;
    }
  {
    size_t tail_cells = layout.cells - layout.cursor_before;
    size_t stale = old_cells > tail_cells ? old_cells - tail_cells : 0;
    size_t stop_row = stale > 0 ? old_layout->end_row : layout.end_row;
    size_t stop_column = stale > 0 ? old_layout->end_column : layout.end_column;

    if (!echoed)
      emit_move (old_layout->cursor_row - (pending ? 1 : 0),
                 layout.cursor_row, layout.cursor_column);
    write_all (STDOUT_FILENO, editor->text + editor->cursor, line_end - editor->cursor);
    write_repeated (" ", stale);
    if (stop_column >= view->columns && layout.cursor_column == 0
        && layout.cursor_row == stop_row + 1)
      return 1;
    /* An echoed rune at the line end already left the cursor there;
       skipping the move keeps a multibyte rune's bytes together, so
       the terminal assembles one rune instead of seeing the escape
       sequences of a repositioning mid-rune. */
    if (!echoed || stale > 0 || editor->cursor != line_end)
      emit_move (stop_row, layout.cursor_row, layout.cursor_column);
    return 0;
  }
}

/* Visual rows from the cursor's physical row down to the input's last
   content row, counting every wrapped row of every line in between —
   what a submit or a C-J must step over to leave the input. */
static size_t
rows_below_cursor (EditorBuffer *editor, const TerminalView *view, int pending)
{
  size_t line_start = editor_line_start (editor, editor->cursor);
  size_t line_end = editor_line_end (editor, line_start);
  size_t physical_row;
  size_t rows;
  LineLayout layout;

  line_layout (editor, line_start, line_end, line_prompt_width (view, line_start),
               view->columns, &layout);
  physical_row = layout.cursor_row - (pending ? 1 : 0);
  rows = layout.rows > physical_row + 1 ? layout.rows - 1 - physical_row : 0;
  while (line_end < editor->length)
    {
      size_t next_start = line_end + 1;

      line_end = editor_line_end (editor, next_start);
      line_layout (editor, next_start, line_end, view->continuation_width,
                   view->columns, &layout);
      rows += layout.rows;
    }
  return rows;
}

/* Step the cursor to the input's last content row, one row above where
   new output belongs (submitting, or opening a new line from an upper
   line). */
static void
step_below_input (EditorBuffer *editor, const TerminalView *view, int pending)
{
  size_t rows = rows_below_cursor (editor, view, pending);
  char sequence[32];

  if (rows == 0)
    return;
  snprintf (sequence, sizeof (sequence), "\033[%zuB", rows);
  write_all (STDOUT_FILENO, sequence, strlen (sequence));
}

/* Map the final byte (and tilde parameter) of a plain CSI or SS3 escape
   sequence onto the control key with the same effect, so arrows and
   Home/End share the Emacs-style handlers: A/B/C/D are the four arrows,
   H and F are Home/End, and parameters 1/4 (or 7/8 on rxvt) are their
   tilde forms. Everything else — function keys, modified sequences —
   returns 0 and stays ignored. */
static int
escape_key (int final, size_t parameter)
{
  if (final == 'A')
    return 16;
  if (final == 'B')
    return 14;
  if (final == 'C')
    return 6;
  if (final == 'D')
    return 2;
  if (final == 'H')
    return 1;
  if (final == 'F')
    return 5;
  if (final == '~' && (parameter == 1 || parameter == 7))
    return 1;
  if (final == '~' && (parameter == 4 || parameter == 8))
    return 5;
  return 0;
}

/* Read one multiline input on a terminal. Enter (CR) submits and returns
   0; C-J opens another line; Emacs-style keys edit within the current
   line or walk between lines, with arrows and Home/End mapped onto the
   matching C-X keys. Returns -1 on EOF, error, or when C-D ends an
   empty input. */
static int editor_read_input (const char *prompt,
                              const char *continuation_prompt, char *buffer,
                              size_t capacity, size_t prefill_length,
                              size_t cursor);

int
editor_read (const char *prompt, const char *continuation_prompt, char *buffer, size_t capacity)
{
  return editor_read_input (prompt, continuation_prompt, buffer, capacity, 0, 0);
}

/* The shared reader behind editor_read. File mode calls it with the
   file's bytes already in buffer: prefill_length seeds the buffer and
   cursor (a byte offset) is where editing starts, so a +LINE hint
   opens the file with the cursor sitting on that line. */
static int
editor_read_input (const char *prompt, const char *continuation_prompt,
                   char *buffer, size_t capacity, size_t prefill_length,
                   size_t cursor)
{
  EditorBuffer editor;
  struct termios original_terminal;
  struct termios raw_terminal;
  int escape_state = 0;
  int escape_modified = 0;
  size_t escape_parameter = 0;
  int cursor_pending = 0;
  TerminalView view;
  AppendCache cache;

  if (prefill_length > 0)
    {
      /* The caller already loaded the file into buffer, so the empty
         init must not terminate it at byte 0: seed the fields directly. */
      editor.text = buffer;
      editor.capacity = capacity;
      editor.length = prefill_length;
      editor.cursor = cursor <= prefill_length ? cursor : prefill_length;
      buffer[prefill_length] = 0;
    }
  else
    editor_init (&editor, buffer, capacity);
  view.prompt = prompt;
  view.continuation = continuation_prompt;
  view.columns = terminal_columns ();
  view.prompt_width = (size_t)editor_span_width (prompt_display (prompt),
                                                 strlen (prompt_display (prompt)));
  view.continuation_width = (size_t)editor_span_width (prompt_display (continuation_prompt),
                                                       strlen (prompt_display (continuation_prompt)));
  cache.start = 0;
  cache.end = 0;
  cache.width = view.prompt_width;
  cache.cells = 0;
  cache.end_row = 0;
  cache.end_column = view.prompt_width;
  if (tcgetattr (STDIN_FILENO, &original_terminal) != 0)
    return -1;
  raw_terminal = original_terminal;
  /* Clearing ICRNL keeps Enter (CR) distinct from C-J (NL); clearing
     ICANON and ECHO hands line editing and echo to this function. */
  raw_terminal.c_lflag &= ~(ICANON | ECHO | ECHONL);
  raw_terminal.c_iflag &= ~(ICRNL | INLCR | IGNCR);
  raw_terminal.c_cc[VMIN] = 1;
  raw_terminal.c_cc[VTIME] = 0;
  if (tcsetattr (STDIN_FILENO, TCSANOW, &raw_terminal) != 0)
    return -1;
  /* The prompt is printed after the switch so its appearance means the
     keyboard protocol is already in effect. */
  if (prompt != NULL && prompt[0] != 0)
    print_prompt (prompt);
  if (prefill_length > 0)
    {
      /* Echo the prefilled bytes verbatim, printing the continuation
         prompt after every newline the way C-J would: the terminal
         wraps the text exactly as it would wrap the same characters
         typed by hand, so the screen ends in the state typing would
         have left and the append cache starts from the layout of the
         cursor's line. */
      size_t line_start = editor_line_start (&editor, editor.cursor);
      size_t line_end = editor_line_end (&editor, editor.cursor);
      size_t width = line_prompt_width (&view, line_start);
      size_t echoed = 0;
      LineLayout layout;

      while (echoed < prefill_length)
        {
          char *newline = memchr (buffer + echoed, '\n',
                                  prefill_length - echoed);
          size_t segment = newline != NULL
                           ? (size_t)(newline - (buffer + echoed))
                           : prefill_length - echoed;

          write_all (STDOUT_FILENO, buffer + echoed, segment);
          echoed += segment;
          if (newline != NULL)
            {
              write_all (STDOUT_FILENO, "\r\n", 2);
              echoed++;
              print_prompt (view.continuation);
            }
        }
      line_layout (&editor, line_start, line_end, width, view.columns, &layout);
      refresh_append_cache (&cache, line_start, line_end, width, &layout);
      cursor_pending = editor.cursor == prefill_length && layout.cells > 0
                       && layout.end_column == view.columns ? 1 : 0;
      if (editor.cursor != prefill_length)
        {
          /* A +LINE hint: walk every line's layout to learn how many
             rows the input spans and how many of them sit above the
             cursor line, then step the terminal cursor back onto that
             line, matching where the buffer cursor now waits. */
          size_t index = 0;
          size_t rows_above = 0;
          size_t rows_total = 0;

          while (index < prefill_length)
            {
              size_t end = editor_line_end (&editor, index);
              size_t line_width = index == 0 ? view.prompt_width
                                             : view.continuation_width;
              LineLayout walked;

              line_layout (&editor, index, end, line_width, view.columns,
                           &walked);
              if (index < line_start)
                rows_above += walked.rows;
              rows_total += walked.rows;
              index = end + 1;
            }
          if (prefill_length > 0 && buffer[prefill_length - 1] == '\n')
            rows_total++;
          emit_move (rows_total - 1, rows_above, width);
          cursor_pending = 0;
        }
    }
  for (;;)
    {
      char character;
      ssize_t received = -1;
      size_t line_start;
      size_t line_end;
      size_t width;

      while (received == -1)
        {
          struct pollfd descriptor = { STDIN_FILENO, POLLIN, 0 };

          /* A signal can land between the prompt draw and the blocking
             read; polling in slices rechecks the interrupt flag instead
             of blocking past a swallowed Ctrl+C. Only EINTR retries, so
             EOF (0) and real errors fall through unchanged. */
          if (interrupt_pending != NULL && interrupt_pending ())
            {
              tcsetattr (STDIN_FILENO, TCSANOW, &original_terminal);
              return -1;
            }
          if (poll (&descriptor, 1, 100) == 1)
            {
              received = read (STDIN_FILENO, &character, 1);
              if (received == -1 && errno != EINTR)
                break;
            }
        }
      line_start = editor_line_start (&editor, editor.cursor);
      line_end = editor_line_end (&editor, editor.cursor);
      width = line_prompt_width (&view, line_start);

      if (received != 1)
        {
          tcsetattr (STDIN_FILENO, TCSANOW, &original_terminal);
          return received == 0 && editor.length != 0 ? 0 : -1;
        }
      if (escape_state == 1)
        {
          escape_state = character == '[' || character == 'O' ? 2 : 0;
          continue;
        }
      if (escape_state == 2)
        {
          int mapped;

          /* Digits accumulate the tilde parameter; a semicolon, or any
             other byte below 0x40, marks a modified or unknown sequence.
             The final byte then closes the sequence: a plain arrow or
             Home/End rewrites `character` to its control-key equivalent
             and falls through to the shared handler below, everything
             else is ignored as before. */
          if ((unsigned char)character < 0x40)
            {
              if (character >= '0' && character <= '9' && !escape_modified)
                escape_parameter = escape_parameter * 10 + (size_t)(character - '0');
              else
                escape_modified = 1;
              continue;
            }
          escape_state = 0;
          if (escape_modified)
            continue;
          mapped = escape_key ((unsigned char)character, escape_parameter);
          if (mapped == 0)
            continue;
          character = mapped;
        }
      if (character == 4)
        {
          /* C-D deletes forward like the TUI, staying on the current
             line; at the end of the whole input it submits what is
             typed, as in a shell, and ends an empty conversation like
             EOF. */
          if (editor.cursor < line_end)
            {
              LineLayout old_layout;
              LineLayout new_layout;
              size_t old_cells;
              size_t removed;

              line_layout (&editor, line_start, line_end, width, view.columns,
                           &old_layout);
              old_cells = old_layout.cells - old_layout.cursor_before;
              removed = editor_delete_forward (&editor);
              cursor_pending = commit_line_edit (&editor, &view, line_start,
                                                 line_end - removed, &old_layout,
                                                 old_cells, 0, cursor_pending,
                                                 &new_layout);
              refresh_append_cache (&cache, line_start, line_end - removed,
                                    width, &new_layout);
            }
          else if (editor.cursor == editor.length)
            {
              if (editor.length == 0)
                {
                  tcsetattr (STDIN_FILENO, TCSANOW, &original_terminal);
                  return -1;
                }
              tcsetattr (STDIN_FILENO, TCSANOW, &original_terminal);
              step_below_input (&editor, &view, cursor_pending);
              write_all (STDOUT_FILENO, "\n", 1);
              return 0;
            }
          continue;
        }
      if (character == '\r')
        {
          /* Enter submits from the last input row so nothing above it
             is left dangling beside the response. */
          tcsetattr (STDIN_FILENO, TCSANOW, &original_terminal);
          step_below_input (&editor, &view, cursor_pending);
          write_all (STDOUT_FILENO, "\n", 1);
          return 0;
        }
      if (character == '\n')
        {
          /* C-J starts a new line within the prompt; when the cursor
             sits on an earlier line it steps down to the last one
             first. */
          step_below_input (&editor, &view, cursor_pending);
          editor.cursor = editor.length;
          if (editor_insert (&editor, "\n", 1) < 0)
            {
              print_prompt ("\r\nerror: input is too long\n");
              tcsetattr (STDIN_FILENO, TCSANOW, &original_terminal);
              return -1;
            }
          line_start = editor.cursor;
          cache.start = line_start;
          cache.end = line_start;
          cache.width = line_prompt_width (&view, line_start);
          cache.cells = 0;
          cache.end_row = 0;
          cache.end_column = cache.width;
          write_all (STDOUT_FILENO, "\r\n", 2);
          if (continuation_prompt != NULL)
            print_prompt (continuation_prompt);
          cursor_pending = 0;
          continue;
        }
      if (character == 127 || character == 8)
        {
          if (editor.cursor > line_start)
            {
              LineLayout old_layout;
              LineLayout new_layout;
              size_t start = editor_rune_start (&editor, editor.cursor);
              size_t rune_cells = (size_t)editor_span_width (editor.text + start,
                                                             editor.cursor - start);
              size_t old_cells;
              size_t removed;

              line_layout (&editor, line_start, line_end, width, view.columns,
                           &old_layout);
              old_cells = old_layout.cells - old_layout.cursor_before + rune_cells;
              removed = editor_delete_backward (&editor);
              cursor_pending = commit_line_edit (&editor, &view, line_start,
                                                 line_end - removed, &old_layout,
                                                 old_cells, 0, cursor_pending,
                                                 &new_layout);
              refresh_append_cache (&cache, line_start, line_end - removed,
                                    width, &new_layout);
            }
          continue;
        }
      if (character == 1 || character == 2 || character == 5 || character == 6)
        {
          /* C-A/C-E move to the line ends, C-B/C-F one rune back/forward;
             moving right reprints the rune under the cursor, which the
             terminal renders identically. Moving left climbs wrapped
             rows through the layout instead of backspaces, so a row's
             first cell is reachable at all. */
          if (character == 1)
            {
              LineLayout layout;

              line_layout (&editor, line_start, line_end, width, view.columns, &layout);
              emit_move (layout.cursor_row - (cursor_pending ? 1 : 0), 0, width);
              editor_move_line_start (&editor);
              cursor_pending = 0;
            }
          else if (character == 2)
            {
              if (editor.cursor > line_start)
                {
                  LineLayout layout;
                  size_t start = editor_rune_start (&editor, editor.cursor);
                  size_t rune_cells = (size_t)editor_span_width (editor.text + start,
                                                                 editor.cursor - start);

                  line_layout (&editor, line_start, line_end, width, view.columns, &layout);
                  if (layout.cursor_column > 0)
                    emit_move (layout.cursor_row - (cursor_pending ? 1 : 0),
                               layout.cursor_row, layout.cursor_column - rune_cells);
                  else
                    emit_move (layout.cursor_row - (cursor_pending ? 1 : 0),
                               layout.cursor_row - 1,
                               view.columns - rune_cells);
                  editor_move_backward (&editor);
                  cursor_pending = 0;
                }
            }
          else if (character == 5)
            {
              LineLayout layout;

              write_all (STDOUT_FILENO, editor.text + editor.cursor,
                         line_end - editor.cursor);
              editor_move_line_end (&editor);
              line_layout (&editor, line_start, line_end, width, view.columns, &layout);
              cursor_pending = layout.end_column >= view.columns;
            }
          else
            {
              if (editor.cursor < editor.length && editor.text[editor.cursor] != '\n')
                {
                  Rune rune;
                  int rune_length = chartorune (&rune, editor.text + editor.cursor);
                  int rune_width = runewidth (rune);
                  LineLayout layout;

                  line_layout (&editor, line_start, line_end, width, view.columns, &layout);
                  write_all (STDOUT_FILENO, editor.text + editor.cursor,
                             (size_t)(rune_length > 0 ? rune_length : 1));
                  editor_move_forward (&editor);
                  cursor_pending = layout.cursor_column + (size_t)rune_width
                                   >= view.columns;
                }
            }
          continue;
        }
      if (character == 16 || character == 14)
        {
          /* C-P/C-N move the cursor between input lines like the TUI,
             keeping the column when the target line is long enough;
             the hop counts the wrapped rows the lines span on screen. */
          LineLayout current;
          int line_down = character == 14;

          line_layout (&editor, line_start, line_end, width, view.columns, &current);
          if (line_down)
            {
              if (line_end >= editor.length)
                continue;
              editor_move_line_down (&editor);
            }
          else
            {
              if (line_start == 0)
                continue;
              editor_move_line_up (&editor);
            }
          {
            size_t target_start = editor_line_start (&editor, editor.cursor);
            size_t target_width = line_prompt_width (&view, target_start);
            LineLayout target;

            line_layout (&editor, target_start, editor_line_end (&editor, editor.cursor),
                         target_width, view.columns, &target);
            if (line_down)
              emit_move (current.cursor_row - (cursor_pending ? 1 : 0),
                         current.rows + target.cursor_row, target.cursor_column);
            else
              emit_move (target.rows + current.cursor_row - (cursor_pending ? 1 : 0),
                         target.cursor_row, target.cursor_column);
          }
          cursor_pending = 0;
          continue;
        }
      if (character == 21)
        {
          /* C-U discards the whole input like the TUI: step to the top
             input row, clear it and everything below — the input is the
             bottom-most content on screen, so the clear touches nothing
             else — and print the first-line prompt again. The step is
             measured in input rows, so every line above the cursor's
             counts, not just the cursor's own line. */
          LineLayout layout;
          size_t input_row = 0;
          size_t index = 0;

          line_layout (&editor, line_start, line_end, width, view.columns, &layout);
          while (index < line_start)
            {
              size_t end = editor_line_end (&editor, index);
              size_t line_width = index == 0 ? view.prompt_width
                                             : view.continuation_width;
              LineLayout line;

              line_layout (&editor, index, end, line_width, view.columns, &line);
              input_row += line.rows;
              index = end + 1;
            }
          emit_move (input_row + layout.cursor_row
                     - (cursor_pending ? 1 : 0), 0, 0);
          write_all (STDOUT_FILENO, "\033[J", 3);
          editor_clear (&editor);
          print_prompt (prompt_display (prompt));
          cache.start = 0;
          cache.end = 0;
          cache.width = view.prompt_width;
          cache.cells = 0;
          cache.end_row = 0;
          cache.end_column = view.prompt_width;
          cursor_pending = 0;
          continue;
        }
      if (character == 11 || character == 23)
        {
          /* C-K kills to the end of the current line and C-W back to the
             start of the word before the cursor; lines below are kept. */
          if (character == 11)
            {
              if (editor.cursor < line_end)
                {
                  LineLayout old_layout;
                  LineLayout new_layout;
                  size_t old_cells;

                  line_layout (&editor, line_start, line_end, width, view.columns,
                               &old_layout);
                  old_cells = old_layout.cells - old_layout.cursor_before;
                  editor_kill_line_end (&editor);
                  cursor_pending = commit_line_edit (&editor, &view, line_start,
                                                     editor.cursor, &old_layout,
                                                     old_cells, 0, cursor_pending,
                                                     &new_layout);
                  refresh_append_cache (&cache, line_start, editor.cursor,
                                        width, &new_layout);
                }
              continue;
            }
          {
            size_t start = editor_word_start (&editor);

            if (start < editor.cursor)
              {
                LineLayout old_layout;
                LineLayout new_layout;
                size_t word_cells = (size_t)editor_span_width (editor.text + start,
                                                               editor.cursor - start);
                size_t old_cells;
                size_t removed;

                line_layout (&editor, line_start, line_end, width, view.columns,
                             &old_layout);
                old_cells = old_layout.cells - old_layout.cursor_before + word_cells;
                removed = editor_delete_word (&editor);
                cursor_pending = commit_line_edit (&editor, &view, line_start,
                                                   line_end - removed, &old_layout,
                                                   old_cells, 0, cursor_pending,
                                                   &new_layout);
                refresh_append_cache (&cache, line_start, line_end - removed,
                                      width, &new_layout);
              }
          }
          continue;
        }
      if (character == 27)
        {
          escape_state = 1;
          escape_modified = 0;
          escape_parameter = 0;
          continue;
        }
      if ((unsigned char)character < 0x20)
        continue;
      {
        LineLayout old_layout;
        size_t old_cells;

        /* A plain ASCII rune appended at the line end is the streaming
           case: the cached geometry extends by one cell, the echo is
           the whole output, and the wrap only repaints when lines
           below the current one shifted. Multibyte runes and mid-line
           inserts take the walk below instead. */
        if ((unsigned char)character < 0x80 && editor.cursor == line_end
            && line_start == cache.start && line_end == cache.end)
          {
            int lines_below = line_end < editor.length;

            if (editor_insert (&editor, &character, 1) < 0)
              {
                print_prompt ("\r\nerror: input is too long\n");
                tcsetattr (STDIN_FILENO, TCSANOW, &original_terminal);
                return -1;
              }
            write_all (STDOUT_FILENO, &character, 1);
            if (cache.end_column >= view.columns)
              {
                cache.end_row++;
                cache.end_column = 1;
                cache.cells++;
                if (lines_below)
                  {
                    LineLayout layout;

                    memset (&layout, 0, sizeof (layout));
                    layout.rows = cache.end_row + 1;
                    layout.cells = cache.cells;
                    layout.cursor_row = cache.end_row;
                    layout.cursor_column = cache.end_column;
                    layout.end_row = cache.end_row;
                    layout.end_column = cache.end_column;
                    reflow_input (&editor, &view, line_start, &layout,
                                  cache.end_row);
                  }
              }
            else
              {
                cache.end_column++;
                cache.cells++;
              }
            cursor_pending = cache.end_column >= view.columns;
            cache.end = line_end + 1;
            continue;
          }
        line_layout (&editor, line_start, line_end, width, view.columns, &old_layout);
        old_cells = old_layout.cells - old_layout.cursor_before;
        if (editor_insert (&editor, &character, 1) < 0)
          {
            print_prompt ("\r\nerror: input is too long\n");
            tcsetattr (STDIN_FILENO, TCSANOW, &original_terminal);
            return -1;
          }
        write_all (STDOUT_FILENO, &character, 1);
        {
          LineLayout new_layout;

          cursor_pending = commit_line_edit (&editor, &view, line_start, line_end + 1,
                                             &old_layout, old_cells, 1, cursor_pending,
                                             &new_layout);
          refresh_append_cache (&cache, line_start, line_end + 1, width, &new_layout);
        }
      }
    }
}

/* --- standalone `editor` subcommand ------------------------------- */

static volatile sig_atomic_t editor_interrupted;

static void
editor_on_signal (int signal_number)
{
  (void)signal_number;
  editor_interrupted = 1;
}

static int
editor_interrupt_is_pending (void)
{
  return editor_interrupted;
}

static void
editor_usage (FILE *stream)
{
  fprintf (stream, "Usage: ai editor [options]\n"
                   "\n"
                   "Options:\n"
                   "--help               shows this list\n"
                   "--version            shows version information\n"
                   "\n"
                   "Keys:\n"
                   "C-J                  open a new line; Enter submits\n"
                   "C-A / C-E            move to the start or end of the line\n"
                   "C-B / C-F            move one rune back or forward\n"
                   "C-P / C-N            move one line up or down\n"
                   "arrows / Home / End  move like C-P/C-N, C-B/C-F, C-A/C-E\n"
                   "backspace / C-D      delete the rune before or after the cursor\n"
                   "C-K                  kill to the end of the line\n"
                   "C-W                  kill back to the start of the word\n"
                   "C-U                  clear every line of the input\n"
                   "\n"
                   "Enter prints the edited text and exits with status 0; C-C,\n"
                   "C-D on an empty input, or EOF cancels with status 130.\n"
                   "\n"
                   "With FILE, edit that file in place: Enter saves it byte\n"
                   "for byte (status 0), aborting leaves it untouched (status\n"
                   "130), and an optional +LINE starts on that line.\n");
}

/* --- standalone file mode ----------------------------------------- */

/* Walk the text as runes and reject anything the decoder reads as an
   error: the editing and echo paths are rune-based, so content that
   does not decode cannot round-trip byte for byte. */
static int
editor_valid_utf8 (const char *text, size_t length)
{
  size_t index = 0;

  while (index < length)
    {
      Rune rune;
      int rune_length = chartorune (&rune, (char *)(text + index));
      int encoded_length;

      if (rune_length <= 0)
        return 0;
      encoded_length = runelen (rune);
      if (rune == Runeerror && encoded_length != rune_length)
        return 0;
      index += (size_t)rune_length;
    }
  return 1;
}

/* Load the file to edit. Returns 0 with *length set; -1 with a message
   printed when the file exists but cannot be read; -2 with a message
   printed when the content cannot be offered for editing. A missing
   file starts empty: it is created only when the edit is accepted,
   never on abort. */
static int
editor_file_load (const char *path, char *buffer, size_t capacity,
                  size_t *length)
{
  FILE *file = fopen (path, "rb");
  size_t read_length;

  if (file == NULL)
    {
      if (errno == ENOENT)
        {
          *length = 0;
          return 0;
        }
      fprintf (stderr, "error: cannot open %s: %s\n", path, strerror (errno));
      return -1;
    }
  read_length = fread (buffer, 1, capacity - 1, file);
  if (ferror (file))
    {
      fprintf (stderr, "error: cannot read %s: %s\n", path, strerror (errno));
      fclose (file);
      return -1;
    }
  if (fgetc (file) != EOF)
    {
      fprintf (stderr, "error: %s is larger than the %d-byte editor buffer\n",
               path, (int)(capacity - 1));
      fclose (file);
      return -2;
    }
  fclose (file);
  if (memchr (buffer, 0, read_length) != NULL)
    {
      fprintf (stderr, "error: %s contains a NUL byte\n", path);
      return -2;
    }
  if (!editor_valid_utf8 (buffer, read_length))
    {
      fprintf (stderr, "error: %s is not valid UTF-8\n", path);
      return -2;
    }
  *length = read_length;
  return 0;
}

/* Byte offset where a +LINE hint places the cursor: the start of that
   line, with line 1 the first line and hints past the last line (or +0)
   clamped into range. */
static size_t
editor_file_hint_offset (const char *buffer, size_t length, long line)
{
  size_t offset = 0;
  size_t current = 1;

  if (line <= 1)
    return 0;
  size_t target = line > 0 ? (size_t)line : 1;

  while (offset < length && current < target)
    {
      if (buffer[offset] == '\n')
        current++;
      offset++;
    }
  return offset;
}

/* Write the edited text back byte for byte. The temporary file lives in
   the same directory so the final rename stays on one filesystem, and
   it inherits the original mode so editing a script under $EDITOR does
   not change its permissions. */
static int
editor_file_save (const char *path, const char *buffer, size_t length)
{
  char temporary[4096];
  struct stat original;
  mode_t mode = 0644;
  const char *slash = strrchr (path, '/');
  size_t directory_length = 0;
  int descriptor;
  FILE *file;

  if (stat (path, &original) == 0)
    mode = original.st_mode & 07777;
  if (slash != NULL)
    directory_length = (size_t)(slash - path) + 1;
  if (directory_length + sizeof (".ai-editor.XXXXXX") > sizeof (temporary))
    {
      fprintf (stderr, "error: %s: path is too long\n", path);
      return -1;
    }
  memcpy (temporary, path, directory_length);
  memcpy (temporary + directory_length, ".ai-editor.XXXXXX",
          sizeof (".ai-editor.XXXXXX"));
  descriptor = mkstemp (temporary);
  if (descriptor < 0)
    {
      fprintf (stderr, "error: %s: cannot create a temporary file: %s\n",
               path, strerror (errno));
      return -1;
    }
  if (fchmod (descriptor, mode) != 0)
    {
      fprintf (stderr, "error: %s: cannot set the file mode: %s\n",
               path, strerror (errno));
      close (descriptor);
      unlink (temporary);
      return -1;
    }
  file = fdopen (descriptor, "wb");
  if (file == NULL)
    {
      fprintf (stderr, "error: %s: cannot write: %s\n", path, strerror (errno));
      close (descriptor);
      unlink (temporary);
      return -1;
    }
  if (fwrite (buffer, 1, length, file) != length)
    {
      fprintf (stderr, "error: %s: cannot write: %s\n", path, strerror (errno));
      fclose (file);
      unlink (temporary);
      return -1;
    }
  if (fclose (file) != 0)
    {
      fprintf (stderr, "error: %s: cannot write: %s\n", path, strerror (errno));
      unlink (temporary);
      return -1;
    }
  if (rename (temporary, path) != 0)
    {
      fprintf (stderr, "error: %s: cannot replace the file: %s\n",
               path, strerror (errno));
      unlink (temporary);
      return -1;
    }
  return 0;
}

/* File mode: edit PATH in place so the command can serve as $EDITOR or
   DVTM_EDITOR. An optional leading +LINE argument starts the cursor on
   that line. Enter saves byte for byte and exits 0; C-C, EOF, or C-D on
   an empty input aborts with the file untouched and exit status 130;
   refused content and write errors exit 1; usage errors exit 2. */
static int
editor_file_main (int argc, char **argv)
{
  static char buffer[EDITOR_STANDALONE_SIZE];
  struct sigaction action;
  const char *path = NULL;
  size_t length = 0;
  size_t cursor;
  long hint = 0;
  int hint_seen = 0;
  int index;

  for (index = 1; index < argc; index++)
    {
      char *argument = argv[index];

      if (!hint_seen && argument[0] == '+')
        {
          size_t digit = 1;
          int digits_only = argument[1] != 0;

          for (; argument[digit] != 0; digit++)
            if (argument[digit] < '0' || argument[digit] > '9')
              digits_only = 0;
          if (digits_only)
            {
              hint = strtol (argument + 1, NULL, 10);
              hint_seen = 1;
              continue;
            }
        }
      if (path == NULL)
        {
          path = argument;
          continue;
        }
      editor_usage (stderr);
      return 2;
    }
  if (path == NULL)
    {
      editor_usage (stderr);
      return 2;
    }
  if (editor_file_load (path, buffer, sizeof (buffer), &length) != 0)
    return 1;
  if (!isatty (STDIN_FILENO))
    {
      fprintf (stderr, "error: editor needs a terminal\n");
      return 1;
    }
  memset (&action, 0, sizeof (action));
  action.sa_handler = editor_on_signal;
  sigemptyset (&action.sa_mask);
  sigaction (SIGINT, &action, NULL);
  sigaction (SIGTERM, &action, NULL);
  editor_interrupted = 0;
  editor_set_interrupt_checker (editor_interrupt_is_pending);
  cursor = length;
  if (hint_seen)
    cursor = editor_file_hint_offset (buffer, length, hint);
  fprintf (stderr, "Multiline: C-J newline, Enter submit.\n");
  if (editor_read_input ("\n[Edit]: ", "[....]: ", buffer, sizeof (buffer),
                         length, cursor) < 0
      || editor_interrupted)
    {
      fprintf (stderr, "\n[bye]\n");
      return 130;
    }
  if (editor_file_save (path, buffer, strlen (buffer)) != 0)
    return 1;
  return 0;
}

/* Edit one multiline input on the terminal with the shared key bindings
   and print it to standard output. Enter submits (status 0); C-C, EOF,
   or C-D on an empty input cancels (status 130). */
int
editor_main (int argc, char **argv)
{
  static char buffer[EDITOR_STANDALONE_SIZE];
  struct sigaction action;

  if (argc > 1 && (strcmp (argv[1], "--help") == 0 || strcmp (argv[1], "-h") == 0))
    {
      editor_usage (stdout);
      return 0;
    }
  if (argc > 1 && strcmp (argv[1], "--version") == 0)
    {
      printf ("ai editor %s %s %s\n"
              "Copyright (C) 2026 The ai Contributors\n"
              "License GPLv3+: GNU GPL version 3 or later <https://gnu.org/licenses/gpl.html>\n"
              "This is free software: you are free to change and redistribute it.\n"
              "There is NO WARRANTY, to the extent permitted by the law.\n",
              VERSION, BUILD_DATE, BUILD_REVISION);
      return 0;
    }
  if (argc > 1)
    return editor_file_main (argc, argv);
  if (!isatty (STDIN_FILENO))
    {
      fprintf (stderr, "error: editor needs a terminal\n");
      return 1;
    }
  memset (&action, 0, sizeof (action));
  action.sa_handler = editor_on_signal;
  sigemptyset (&action.sa_mask);
  sigaction (SIGINT, &action, NULL);
  sigaction (SIGTERM, &action, NULL);
  editor_interrupted = 0;
  editor_set_interrupt_checker (editor_interrupt_is_pending);
  fprintf (stderr, "Multiline: C-J newline, Enter submit.\n");
  if (editor_read ("\n[Edit]: ", "[....]: ", buffer, sizeof (buffer)) < 0
      || editor_interrupted)
    {
      fprintf (stderr, "\n[bye]\n");
      return 130;
    }
  write_all (STDOUT_FILENO, buffer, strlen (buffer));
  write_all (STDOUT_FILENO, "\n", 1);
  return 0;
}
