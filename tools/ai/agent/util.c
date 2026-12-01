#define _GNU_SOURCE

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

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
  if (length > buffer->capacity - buffer->length)
    return -1;
  memcpy (buffer->data + buffer->length, data, length);
  buffer->length += length;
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
/* /quiet: fold AI-run command output on screen to a tail peek plus totals.
   Display only — the model's bounded tail is built by append_bounded_output,
   so the conversation never sees this fold. */
static int quiet_output;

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

static const char *
terminal_style (const char *text)
{
  if (!terminal_styling)
    return NULL;
  while (*text == '\n' || *text == '\r')
    text++;
  if (strncmp (text, "error:", 6) == 0 || strncmp (text, "Error:", 6) == 0)
    return "\033[1;31m";
  if (strncmp (text, "[AI request", 12) == 0 || strncmp (text, "[live steering", 14) == 0
      || strncmp (text, "[command", 8) == 0 || strncmp (text, "[output folded", 14) == 0
      || strncmp (text, "[context", 8) == 0 || strncmp (text, "[skill]", 7) == 0
      || strncmp (text, "[shell", 6) == 0
      || strncmp (text, "[job", 4) == 0
      || strncmp (text, "[Plan", 5) == 0 || strncmp (text, "[force mode", 11) == 0
      || strncmp (text, "[retrying", 9) == 0 || strncmp (text, "[usage]", 7) == 0
      || strncmp (text, "[session]", 9) == 0 || strncmp (text, "[file read", 10) == 0
      || strncmp (text, "[dir listing", 12) == 0 || strncmp (text, "[patch applied", 14) == 0)
    return "\033[1;35m";
  if (strncmp (text, "[AI requests command]", 21) == 0 || strncmp (text, "[AI Response]", 13) == 0
      || strncmp (text, "[AI reads file]", 15) == 0 || strncmp (text, "[AI lists dir]", 14) == 0
      || strncmp (text, "[AI starts job]", 15) == 0 || strncmp (text, "[AI stops job]", 14) == 0
      || strncmp (text, "[AI requests patch]", 19) == 0)
    return "\033[1;36m";
  if (strncmp (text, "[You]", 5) == 0)
    return "\033[1;32m";
  return NULL;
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

/* The folded peek keeps as many bytes as it keeps lines honest: big enough
   to carry the tail of a build log, small enough that a quiet screen stays
   a conversation. */
#define FOLD_TAIL_BYTES 512

void
print_folded_output (const char *output, size_t length, size_t dropped, const char *state)
{
  size_t start = length > FOLD_TAIL_BYTES ? length - FOLD_TAIL_BYTES : 0;

  /* A byte-aligned window can start mid-line and mid-character; step to
     the next line boundary when the window holds one, so the peek reads
     as whole lines. A single line longer than the window keeps its byte
     cut — sanitize_data_text renders any broken lead as \xNN. */
  if (start > 0)
    {
      const char *newline = memchr (output + start, '\n', length - start);

      if (newline != NULL)
        start = (size_t)(newline - output) + 1;
    }
  print_formatted ("[output folded: %zu bytes, %s; last bytes follow; /quiet shows all output]\n",
                   dropped + length, state);
  write_sanitized (output + start, length - start);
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
  if (output_partial_line)
    print_formatted ("\n");
}

void
live_steering_prompt (void)
{
  print_formatted ("[AI request active]\n[live steering active]\n");
}

void
print_editor_prompt (const char *text)
{
  print_formatted ("%s", text);
}
