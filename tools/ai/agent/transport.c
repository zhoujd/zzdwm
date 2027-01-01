/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "def.h"
#include "json.h"
#include "state.h"
#include "tool.h"
#include "transport.h"
#include "util.h"

/* Limits for the endpoint description, the request line, and the retry
   policy. MAX_REQUEST bounds the built body; the streamed response has its
   own limits below. */
#define MAX_ENDPOINT 512
#define MAX_HOST 128
#define MAX_KEY 512
#define MAX_HTTP_ATTEMPTS 5
#define MAX_RETRY_AFTER 60
#define MAX_REQUEST (512 * 1024)
/* Seconds between refreshes of the plain-terminal waiting heartbeat. */
#define HEARTBEAT_SECONDS 3

/* Endpoint state, filled once by the configure_* functions; the fallback
   URL (DEFAULT_ENDPOINT) comes from def.h. */
static char endpoint[MAX_ENDPOINT] = DEFAULT_ENDPOINT;
static char api_host[MAX_HOST] = "127.0.0.1";
static char api_path[MAX_PATH] = "/v1/chat/completions";
static int api_port = 8090;
static char api_key[MAX_KEY];
static int api_timeout = 300;
/* EAI_AGAIN from the resolver: worth one retry, unlike a dead name. */
static int resolve_transient;
/* Stream echo state, shared between the request thread and the main
   thread; the volatile ones are written by one and read by the other. */
static int stream_printed_content;
static int stream_terminated;

/* Registered once from ai_main: the request-body builder (ai.c's
   build_request) and the live-input hooks the main thread drives while a
   request runs. */
static TransportRequestBuilder request_builder;
static TransportLiveInputHook live_input_begin;
static TransportLiveInputHook live_input_steer_prompt;
static TransportLiveInputHook live_input_poll;
static TransportLiveInputHook live_input_end;
static TransportHeartbeatHook live_input_heartbeat;
static TransportLiveInputHook live_input_heartbeat_erase;
static int live_input_show_prompt;
/* Set while the threaded wait loop owns the terminal: the worker thread
   must not print streamed content itself, because the wait loop parks the
   cursor on the steering input line with the heartbeat's reserved row
   above it, and only the wait loop knows when that row math is safe.
   Stream printing is deferred to the wait loop's tick and final flushes. */
static int wait_loop_owns_output;
/* Set while a network-level failure — a refused, reset, or unreachable
   endpoint, or a resolver hiccup — has the request inside its retry
   backoff, and cleared once a connection is established again. While it
   holds, the wait loop's heartbeat and the TUI's border status name the
   wait "reconnecting" instead of "working": the model is
   not the thing being waited on. Server-side retries (429, 5xx, an
   empty stream) leave it clear. Plain int like wait_loop_owns_output:
   written by the worker, read by the wait loop. */
static int network_reconnecting;


/* Like parse_positive_integer, but 0 is accepted and means unlimited. */
int
transport_parse_timeout_seconds (const char *text, int maximum)
{
  char *end;
  long value;

  errno = 0;
  value = strtol (text, &end, 10);
  if (errno == ERANGE || end == text || *end != 0 || value < 0 || value > maximum)
    return -1;
  return (int)value;
}

static int
valid_host (const char *host, size_t length)
{
  size_t index;

  if (length == 0 || length >= MAX_HOST)
    return 0;
  for (index = 0; index < length; index++)
    if (!isalnum ((unsigned char)host[index]) && host[index] != '.' && host[index] != '-')
      return 0;
  return 1;
}

int
transport_configure_endpoint (const char *value)
{
  const char *host;
  const char *slash;
  const char *end;
  const char *port;
  size_t host_length;
  size_t path_length;
  long number;
  char *parse_end;
  int conversion_error;

  if (value == NULL || strncmp (value, "http://", 7) != 0)
    {
      print_formatted ("error: AI_API_URL must be an http:// URL\n");
      return -1;
    }
  host = value + 7;
  slash = strchr (host, '/');
  end = slash != NULL ? slash : host + strlen (host);
  port = memchr (host, ':', (size_t)(end - host));
  if (port != NULL)
    {
      host_length = (size_t)(port - host);
      port++;
      errno = 0;
      number = strtol (port, &parse_end, 10);
      conversion_error = errno == ERANGE;
      if (parse_end != end || conversion_error || number <= 0 || number > 65535)
        {
          print_formatted ("error: AI_API_URL port is invalid\n");
          return -1;
        }
      api_port = (int)number;
    }
  else
    {
      host_length = (size_t)(end - host);
      api_port = 80;
    }
  if (host_length == 0 || host_length >= sizeof (api_host))
    {
      print_formatted ("error: AI_API_URL host is too long\n");
      return -1;
    }
  memcpy (api_host, host, host_length);
  api_host[host_length] = 0;
  if (!valid_host (api_host, host_length))
    {
      print_formatted ("error: endpoint host must be an IPv4 address or hostname\n");
      return -1;
    }
  path_length = slash != NULL ? strlen (slash) : 0;
  if (path_length == 0)
    strcpy (api_path, "/v1/chat/completions");
  else if (path_length >= sizeof (api_path))
    {
      print_formatted ("error: AI_API_URL path is too long\n");
      return -1;
    }
  else
    strcpy (api_path, slash);
  if (strcmp (api_path, "/") == 0)
    strcpy (api_path, "/v1/chat/completions");
  else if (strcmp (api_path, "/v1") == 0)
    {
      if (path_length + strlen ("chat/completions") >= sizeof (api_path))
        {
          print_formatted ("error: AI_API_URL path is too long\n");
          return -1;
        }
      if (api_path[path_length - 1] == '/')
        memcpy (api_path + path_length, "chat/completions", 17);
      else
        memcpy (api_path + path_length, "/chat/completions", 18);
    }
  else if (path_length > 1 && api_path[path_length - 1] == '/')
    {
      if (path_length + strlen ("chat/completions") >= sizeof (api_path))
        {
          print_formatted ("error: AI_API_URL path is too long\n");
          return -1;
        }
      memcpy (api_path + path_length, "chat/completions", 17);
    }
  if (strlen (value) >= sizeof (endpoint))
    {
      print_formatted ("error: AI_API_URL is too long\n");
      return -1;
    }
  strcpy (endpoint, value);
  return 0;
}

static int
valid_header_value (const char *value)
{
  size_t index;

  for (index = 0; value[index] != 0; index++)
    if (value[index] < 0x21 || value[index] > 0x7e)
      return 0;
  return 1;
}

int
transport_set_api_key (const char *key)
{
  if (strlen (key) >= sizeof (api_key) || !valid_header_value (key))
    {
      print_formatted ("error: API key is invalid\n");
      return -1;
    }
  strcpy (api_key, key);
  return 0;
}

void
transport_set_timeout (int seconds)
{
  api_timeout = seconds;
}

const char *
transport_api_host (void)
{
  return api_host;
}

int
transport_api_port (void)
{
  return api_port;
}

const char *
transport_api_path (void)
{
  return api_path;
}

int
transport_api_timeout (void)
{
  return api_timeout;
}

/* Whether the stream receiver already echoed response text to the
   terminal: the buffered fallback print in process_response is skipped so
   the text is not shown twice. */
int
transport_stream_printed_content (void)
{
  return stream_printed_content;
}

static int
header_equal (const char *line, size_t length, const char *name)
{
  size_t name_length = strlen (name);

  return length > name_length && strncasecmp (line, name, name_length) == 0 && line[name_length] == ':';
}

/* Streaming (SSE) response handling. When the endpoint answers with
   "text/event-stream" the deltas are printed as they arrive and the final
   message is reassembled into the same JSON shape the buffered path parses,
   so conversation state, session logs, and tool dispatch stay identical.
   Output discipline: the worker thread only accumulates bytes; the main
   thread is the sole writer to stdout, flushing new deltas between input
   polls and once more after the worker joins. */

#define MAX_SSE_EVENT (128 * 1024)
/* MAX_STREAM_ARGUMENTS is defined in tool.h: the per-call overflow error
   reported to the model names the same number, so the layers share it. */
/* Extracted answer text: the assembled reply must still fit the response
   buffer, but reasoning models can easily write more prose than MAX_LINE. */
#define MAX_STREAM_CONTENT (128 * 1024)
/* Sanity bound on the raw stream: SSE framing and reasoning deltas are
   scanned and discarded, so this only guards a runaway stream. */
#define MAX_STREAM_TOTAL (32 * 1024 * 1024)

static char stream_content[MAX_STREAM_CONTENT];
static volatile size_t stream_available;
static volatile size_t stream_flushed;
static volatile sig_atomic_t stream_active;

typedef struct
{
  int chunked;
  size_t chunk_remaining;
  int chunk_header;
  int chunk_terminator;
  char line[MAX_SSE_EVENT];
  size_t line_length;
  char size[32];
  size_t size_length;
  char event[MAX_SSE_EVENT];
  size_t event_length;
} StreamScan;

typedef struct
{
  char id[MAX_ID];
  char name[MAX_NAME];
  size_t name_length;
  char arguments[MAX_STREAM_ARGUMENTS];
  size_t arguments_length;
  /* Set when the name or arguments outran their buffer: the call is
     rejected downstream instead of failing the whole stream. */
  int overflow;
} StreamToolCall;

typedef struct
{
  StreamScan scan;
  StreamToolCall calls[MAX_TOOL_CALLS];
  size_t call_count;
  size_t content_length;
  long prompt_tokens;
  long completion_tokens;
  int have_usage;
  int done;
  int failed;
} StreamState;

static int
stream_append_data (char *buffer, size_t *length, size_t capacity, const char *data, size_t data_length)
{
  if (*length >= capacity || data_length >= capacity - *length)
    return -1;
  memcpy (buffer + *length, data, data_length);
  *length += data_length;
  buffer[*length] = 0;
  return 0;
}

/* Handle one complete SSE event: the accumulated `data:` payload. */
static void
stream_dispatch (StreamState *state)
{
  StreamScan *scan = &state->scan;
  cJSON *event;
  const cJSON *choices;
  const cJSON *choice;
  const cJSON *delta;
  const cJSON *item;
  const cJSON *usage;
  char *text;

  if (scan->event_length == 0)
    return;
  if (scan->event[scan->event_length - 1] == '\n')
    scan->event_length--;
  scan->event[scan->event_length] = 0;
  if (strcmp (scan->event, "[DONE]") == 0)
    {
      state->done = 1;
      return;
    }
  event = cJSON_Parse (scan->event);
  if (event == NULL)
    return; /* Not JSON (a keep-alive ping); resync at the next event. */
  item = cJSON_GetObjectItemCaseSensitive (event, "error");
  if (cJSON_IsObject (item))
    {
      char message[MAX_LINE];
      const cJSON *detail = cJSON_GetObjectItemCaseSensitive (item, "message");

      if (copy_json_string (detail, message, sizeof (message)) == 0)
        {
          char safe[MAX_LINE];

          sanitize_data_text (safe, sizeof (safe), message, strlen (message));
          print_formatted ("error: AI endpoint: %s\n", safe);
        }
      else
        print_formatted ("error: AI endpoint returned an error response\n");
      cJSON_Delete (event);
      state->failed = 1;
      return;
    }
  choices = cJSON_GetObjectItemCaseSensitive (event, "choices");
  choice = cJSON_IsArray (choices) ? cJSON_GetArrayItem (choices, 0) : NULL;
  delta = choice != NULL ? cJSON_GetObjectItemCaseSensitive (choice, "delta") : NULL;
  if (delta != NULL)
    {
      item = cJSON_GetObjectItemCaseSensitive (delta, "content");
      if (cJSON_IsString (item))
        {
          text = cJSON_GetStringValue (item);
          if (text[0] != 0
              && stream_append_data (stream_content, &state->content_length, sizeof (stream_content), text,
                                     strlen (text)) == 0)
            stream_available = state->content_length;
          else if (text[0] != 0)
            {
              print_formatted ("error: assistant content is too long or malformed\n");
              cJSON_Delete (event);
              state->failed = 1;
              return;
            }
        }
      item = cJSON_GetObjectItemCaseSensitive (delta, "tool_calls");
      if (cJSON_IsArray (item))
        {
          const cJSON *entry;

          cJSON_ArrayForEach (entry, item)
          {
            const cJSON *index_item = cJSON_GetObjectItemCaseSensitive (entry, "index");
            const cJSON *id_item;
            const cJSON *function;
            StreamToolCall *call;
            int index = 0;

            if (cJSON_IsNumber (index_item))
              index = (int)index_item->valuedouble;
            if (index < 0 || index >= MAX_TOOL_CALLS)
              continue;
            if ((size_t)index >= state->call_count)
              state->call_count = (size_t)index + 1;
            call = &state->calls[index];
            id_item = cJSON_GetObjectItemCaseSensitive (entry, "id");
            if (cJSON_IsString (id_item))
              {
                text = cJSON_GetStringValue (id_item);
                if (text[0] != 0)
                  snprintf (call->id, sizeof (call->id), "%s", text);
              }
            function = cJSON_GetObjectItemCaseSensitive (entry, "function");
            if (cJSON_IsObject (function))
              {
                const cJSON *fragment = cJSON_GetObjectItemCaseSensitive (function, "name");

                if (cJSON_IsString (fragment))
                  {
                    text = cJSON_GetStringValue (fragment);
                    if (text[0] != 0 && call->overflow == 0
                        && stream_append_data (call->name, &call->name_length, sizeof (call->name), text,
                                               strlen (text)) < 0)
                      {
                        /* One oversized name is one broken call, not a
                           broken stream: mark the call, drop what partially
                           arrived, and let the rest of the response through.
                           The dispatcher reports it to the model. */
                        call->overflow = 1;
                        strcpy (call->name, "unknown");
                        call->name_length = strlen (call->name);
                        print_formatted ("error: AI stream tool name is too long\n");
                        cJSON_Delete (event);
                        return;
                      }
                  }
                fragment = cJSON_GetObjectItemCaseSensitive (function, "arguments");
                if (cJSON_IsString (fragment))
                  {
                    text = cJSON_GetStringValue (fragment);
                    if (text[0] != 0 && call->overflow == 0
                        && stream_append_data (call->arguments, &call->arguments_length, sizeof (call->arguments),
                                               text, strlen (text)) < 0)
                      {
                        /* Same policy as the name above: a call whose
                           arguments outrun the delivery bound is rejected
                           per call, after the scan, by the dispatcher. */
                        call->overflow = 1;
                        call->arguments[0] = 0;
                        call->arguments_length = 0;
                        print_formatted ("error: AI stream tool arguments exceed limit\n");
                        cJSON_Delete (event);
                        return;
                      }
                  }
              }
          }
        }
    }
  usage = cJSON_GetObjectItemCaseSensitive (event, "usage");
  if (cJSON_IsObject (usage))
    {
      const cJSON *number;

      number = cJSON_GetObjectItemCaseSensitive (usage, "prompt_tokens");
      if (cJSON_IsNumber (number))
        state->prompt_tokens = (long)number->valuedouble;
      number = cJSON_GetObjectItemCaseSensitive (usage, "completion_tokens");
      if (cJSON_IsNumber (number))
        state->completion_tokens = (long)number->valuedouble;
      state->have_usage = 1;
    }
  cJSON_Delete (event);
}

/* Handle one completed SSE line (newline consumed, CR not yet stripped). */
static void
stream_feed_line (StreamState *state, const char *line, size_t length)
{
  StreamScan *scan = &state->scan;

  if (length > 0 && line[length - 1] == '\r')
    length--;
  if (length == 0)
    {
      if (scan->event_length > 0)
        {
          stream_dispatch (state);
          scan->event_length = 0;
        }
      return;
    }
  if (line[0] == ':')
    return; /* Comment, e.g. a keep-alive ping. */
  if (length > 5 && memcmp (line, "data:", 5) == 0)
    {
      size_t skip = line[5] == ' ' ? 6 : 5;

      if (stream_append_data (scan->event, &scan->event_length, sizeof (scan->event), line + skip,
                             length - skip) < 0
          || stream_append_data (scan->event, &scan->event_length, sizeof (scan->event), "\n", 1) < 0)
        {
          print_formatted ("error: AI stream event exceeds limit\n");
          state->failed = 1;
        }
      return;
    }
  /* event:, id:, and retry: fields carry nothing this client needs. */
}

/* Dechunk (when needed) and split raw body bytes into SSE lines. */
static void
stream_feed_bytes (StreamState *state, const char *data, size_t length)
{
  StreamScan *scan = &state->scan;
  size_t index;

  for (index = 0; index < length && !state->done && !state->failed; index++)
    {
      char byte = data[index];

      if (!scan->chunked)
        {
          if (byte == '\n')
            {
              stream_feed_line (state, scan->line, scan->line_length);
              scan->line_length = 0;
            }
          else if (scan->line_length + 1 >= sizeof (scan->line))
            {
              print_formatted ("error: AI stream line exceeds limit\n");
              state->failed = 1;
              return;
            }
          else
            scan->line[scan->line_length++] = byte;
        }
      else if (scan->chunk_terminator > 0)
        {
          /* Swallow the CRLF that follows every chunk's data. */
          scan->chunk_terminator--;
          if (scan->chunk_terminator == 0)
            scan->chunk_header = 1;
        }
      else if (scan->chunk_header)
        {
          if (byte == '\n')
            {
              char *end;
              unsigned long chunk;

              errno = 0;
              scan->size[scan->size_length] = 0;
              chunk = strtoul (scan->size, &end, 16);
              if (errno == ERANGE || end == scan->size || chunk > MAX_RESPONSE)
                {
                  print_formatted ("error: AI stream chunk header is malformed\n");
                  state->failed = 1;
                  return;
                }
              scan->size_length = 0;
              scan->chunk_remaining = (size_t)chunk;
              scan->chunk_header = 0;
              if (chunk == 0)
                state->done = 1;
            }
          else if (scan->size_length + 1 >= sizeof (scan->size))
            {
              print_formatted ("error: AI stream chunk header is malformed\n");
              state->failed = 1;
              return;
            }
          else
            scan->size[scan->size_length++] = byte;
        }
      else
        {
          if (byte == '\n')
            {
              stream_feed_line (state, scan->line, scan->line_length);
              scan->line_length = 0;
            }
          else if (scan->line_length + 1 >= sizeof (scan->line))
            {
              print_formatted ("error: AI stream line exceeds limit\n");
              state->failed = 1;
              return;
            }
          else
            scan->line[scan->line_length++] = byte;
          if (scan->chunk_remaining > 0 && --scan->chunk_remaining == 0)
            scan->chunk_terminator = 2;
        }
    }
}

/* Main-thread only: write any newly accumulated deltas to stdout. */
static void
stream_flush_output (int final)
{
  size_t available = stream_available;
  size_t pending;

  if (stream_flushed >= available)
    pending = 0;
  else
    pending = available - stream_flushed;
  if (pending > 0)
    {
      if (!stream_printed_content)
        {
          /* Set the flag before printing: the wait loop reads it to decide
             whether the heartbeat's reserved row is still safe to delete,
             and the header's write moves the cursor off the input line
             before the flag would announce it. */
          stream_printed_content = 1;
          print_formatted ("\n[AI Response]:\n");
        }
      write_sanitized (stream_content + stream_flushed, pending);
      stream_flushed = available;
    }
  /* The request thread and the main loop both finish the stream; emit the
     terminating newline only once. */
  if (final && stream_printed_content && !stream_terminated)
    {
      write_all (STDOUT_FILENO, "\n", 1);
      print_partial_line_reset ();
      stream_terminated = 1;
    }
}

/* Reassemble the accumulated deltas into the buffered response shape. */
static int
stream_finish (StreamState *state, char *body, size_t capacity, size_t *response_length)
{
  Buffer buffer = { body, capacity > 0 ? capacity - 1 : 0, 0 };
  size_t index;
  char id_text[MAX_ID];
  int ok;

  ok = buffer_append_string (&buffer, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"") >= 0
       && append_json_string_body (&buffer, stream_content, state->content_length) >= 0
       && buffer_append_string (&buffer, "\"") >= 0;
  if (ok && state->call_count > 0)
    {
      int emitted = 0;

      ok = buffer_append_string (&buffer, ",\"tool_calls\":[") >= 0;
      for (index = 0; ok && index < state->call_count; index++)
        {
          StreamToolCall *call = &state->calls[index];

          if (call->name[0] == 0)
            continue;
          if (call->id[0] != 0)
            snprintf (id_text, sizeof (id_text), "%s", call->id);
          else
            snprintf (id_text, sizeof (id_text), "tool-%zu", index);
          ok = (emitted == 0 || buffer_append_string (&buffer, ",") >= 0)
               && buffer_append_string (&buffer, "{\"id\":\"") >= 0
               && append_json_string_body (&buffer, id_text, strlen (id_text)) >= 0
               && buffer_append_string (&buffer, "\",\"type\":\"function\",\"function\":{\"name\":\"") >= 0
               && append_json_string_body (&buffer, call->name, call->name_length) >= 0
               && buffer_append_string (&buffer, "\",\"arguments\":\"") >= 0
               && append_json_string_body (&buffer, call->arguments, call->arguments_length) >= 0
               && buffer_append_string (&buffer, "\"") >= 0;
          /* Private transport marker: this call outran the delivery bound
             and its text was discarded in flight. toolcall_parse turns it
             into a per-call error instead of a malformed-arguments one;
             no producer other than the stream scanner sets it. */
          if (ok && call->overflow)
            ok = buffer_append_string (&buffer, ",\"overflow\":true") >= 0;
          if (ok)
            ok = buffer_append_string (&buffer, "}}") >= 0;
          emitted = 1;
        }
      if (ok)
        ok = buffer_append_string (&buffer, "]") >= 0;
    }
  if (ok)
    ok = buffer_append_string (&buffer, "}}]") >= 0;
  if (ok && state->have_usage)
    {
      char usage_text[160];

      snprintf (usage_text, sizeof (usage_text),
                ",\"usage\":{\"prompt_tokens\":%ld,\"completion_tokens\":%ld,\"total_tokens\":%ld}",
                state->prompt_tokens, state->completion_tokens, state->prompt_tokens + state->completion_tokens);
      ok = buffer_append_string (&buffer, usage_text) >= 0;
    }
  if (ok)
    ok = buffer_append_string (&buffer, "}") >= 0;
  if (!ok)
    return -1;
  body[buffer.length] = 0;
  *response_length = buffer.length;
  return 0;
}

/* Streaming receiver. SSE events are scanned and their payload extracted
   incrementally, so the raw stream bytes are never retained: only the
   answer text, the tool calls, and the usage counters are kept. The raw
   stream may therefore exceed the response buffer by any amount — a
   reasoning model can emit megabytes of discarded reasoning deltas
   before its first answer token — and the response buffer is used solely
   for the final assembled JSON. */
static int
receive_stream (int socket_fd, char *response, size_t capacity, size_t total,
                size_t *response_length, char **body, int chunked, int *error_number)
{
  static StreamState state;
  static char scratch[16 * 1024];
  time_t deadline;
  fd_set read_set;
  size_t body_offset = (size_t)(*body - response);
  size_t streamed = 0;

  memset (&state, 0, sizeof (state));
  state.scan.chunked = chunked;
  state.scan.chunk_header = chunked;
  stream_content[0] = 0;
  stream_available = 0;
  stream_flushed = 0;
  stream_terminated = 0;
  stream_active = 1;
  stream_feed_bytes (&state, *body, total - body_offset);
  /* A streaming reply can run long, so the timeout is per quiet period. */
  deadline = time (NULL) + api_timeout;
  while (!state.done && !state.failed)
    {
      ssize_t received;
      int ready;
      time_t remaining;

      if (interrupted)
        {
          *error_number = EINTR;
          return -1;
        }
      FD_ZERO (&read_set);
      FD_SET (socket_fd, &read_set);
      remaining = deadline - time (NULL);
      if (remaining <= 0)
        {
          *error_number = ETIMEDOUT;
          return -3;
        }
      {
        struct timeval timeout = { remaining, 0 };

        ready = select (socket_fd + 1, &read_set, NULL, NULL, &timeout);
      }
      if (ready < 0)
        {
          if (errno == EINTR && !interrupted)
            continue;
          *error_number = errno;
          return -1;
        }
      if (ready == 0)
        {
          *error_number = ETIMEDOUT;
          return -3;
        }
      received = recv (socket_fd, scratch, sizeof (scratch), 0);
      if (received < 0)
        {
          if (errno == EINTR && !interrupted)
            continue;
          *error_number = errno;
          return -1;
        }
      if (received == 0)
        break;
      streamed += (size_t)received;
      if (streamed > MAX_STREAM_TOTAL)
        {
          print_formatted ("error: AI stream exceeds total size limit\n");
          *error_number = EOVERFLOW;
          return -5;
        }
      deadline = time (NULL) + api_timeout;
      stream_feed_bytes (&state, scratch, (size_t)received);
    }
  stream_active = 0;
  if (state.failed)
    {
      /* An explicit error event, a limit overrun, or malformed SSE: the
         specific reason is already on screen. That is a definitive
         answer or a permanent fault, never a transient stumble — no
         retry (status -5, distinct from the empty-stream -4). */
      *error_number = EPROTO;
      return -5;
    }
  if (interrupted)
    {
      *error_number = EINTR;
      return -1;
    }
  if (!state.done && state.content_length == 0 && state.call_count == 0)
    {
      /* Distinct status for the receive path: a recovered retry shows
         only the retry notice, and the reason line moves to the give-up
         branch in post_endpoint_once. */
      *error_number = EPROTO;
      return -4;
    }
  *body = response;
  if (stream_finish (&state, response, capacity, response_length) < 0)
    {
      print_formatted ("error: AI response exceeds conversation limit\n");
      *error_number = EOVERFLOW;
      return -1;
    }
  return 0;
}

static int
receive_response (int socket_fd, char *response, size_t capacity, size_t *response_length, char **body,
                  int *error_number, int *http_status, int *retry_after)
{
  time_t deadline;
  fd_set read_set;
  size_t total = 0;
  char *header_end = NULL;
  size_t content_length = 0;
  int have_content_length = 0;
  int chunked = 0;
  int event_stream = 0;
  int status = 0;
  char *line;

  *error_number = EIO;
  *http_status = 0;
  *retry_after = 0;
  deadline = time (NULL) + api_timeout;
  while (total < capacity - 1)
    {
      ssize_t received;
      int ready;
      time_t remaining;

      if (interrupted)
        {
          *error_number = EINTR;
          return -1;
        }
      FD_ZERO (&read_set);
      FD_SET (socket_fd, &read_set);
      remaining = deadline - time (NULL);
      if (remaining <= 0)
        {
          *error_number = ETIMEDOUT;
          return -3;
        }
      {
        struct timeval timeout = { remaining, 0 };

        ready = select (socket_fd + 1, &read_set, NULL, NULL, &timeout);
      }
      if (ready < 0)
        {
          if (errno == EINTR && !interrupted)
            continue;
          *error_number = errno;
          return -1;
        }
      if (ready == 0)
        {
          *error_number = ETIMEDOUT;
          return -3;
        }
      received = recv (socket_fd, response + total, capacity - 1 - total, 0);
      if (received < 0)
        {
          if (errno == EINTR && !interrupted)
            continue;
          *error_number = errno;
          return -1;
        }
      if (received == 0)
        break;
      total += (size_t)received;
      response[total] = 0;
      if (header_end == NULL)
        {
          header_end = strstr (response, "\r\n\r\n");
          if (header_end != NULL)
            {
              int code = 0;

              if (sscanf (response, "HTTP/%*d.%*d %d", &code) != 1)
                {
                  *error_number = EPROTO;
                  return -1;
                }
              status = code;
              *http_status = code;
              *body = header_end + 4;
            }
        }
      if (header_end != NULL)
        {
          line = response;
          while (line < header_end && line[0] != '\r')
            {
              char *next = memchr (line, '\r', (size_t)(header_end - line));
              size_t length;

              if (next == NULL)
                next = header_end;
              length = (size_t)(next - line);

              if (header_equal (line, length, "Content-Length"))
                {
                  char *end;
                  const char *value_start;
                  unsigned long value;
                  int conversion_error;

                  value_start = line + 15;
                  while (value_start < next && (*value_start == ' ' || *value_start == '\t'))
                    value_start++;
                  errno = 0;
                  value = strtoul (value_start, &end, 10);
                  conversion_error = errno == ERANGE;
                  if (conversion_error || end > next || end == value_start || value > MAX_RESPONSE)
                    {
                      *error_number = conversion_error ? ERANGE : EPROTO;
                      return -1;
                    }
                  content_length = (size_t)value;
                  have_content_length = 1;
                }
              else if (header_equal (line, length, "Transfer-Encoding") && length > 19
                       && strncasecmp (line + 18, " chunked", 8) == 0)
                chunked = 1;
              else if (header_equal (line, length, "Content-Type"))
                {
                  const char *value_start = line + 13;

                  while (value_start < next && (*value_start == ' ' || *value_start == '\t'))
                    value_start++;
                  if ((size_t)(next - value_start) >= 17
                      && strncasecmp (value_start, "text/event-stream", 17) == 0)
                    event_stream = 1;
                }
              else if (header_equal (line, length, "Retry-After"))
                {
                  char *end;
                  const char *value_start;
                  unsigned long value;

                  value_start = line + 12;
                  while (value_start < next && (*value_start == ' ' || *value_start == '\t'))
                    value_start++;
                  errno = 0;
                  value = strtoul (value_start, &end, 10);
                  /* Only the integer-seconds form is honored; an HTTP date
                     or junk is ignored and the exponential backoff applies. */
                  if (errno != ERANGE && end == next && value <= MAX_TIMEOUT)
                    *retry_after = (int)value;
                }
              line = next + 2;
            }
          if (event_stream && status >= 200 && status < 300)
            return receive_stream (socket_fd, response, capacity, total, response_length, body, chunked,
                                   error_number);
          if (have_content_length && total >= (size_t)(*body - response) + content_length)
            break;
          if (chunked && strstr (response, "\r\n0\r\n") != NULL)
            break;
        }
    }
  response[total] = 0;
  if (header_end == NULL)
    {
      *error_number = EPROTO;
      return -1;
    }
  if (status < 200 || status >= 300)
    {
      cJSON *payload = cJSON_Parse (*body);
      const cJSON *detail = NULL;

      if (payload != NULL)
        {
          const cJSON *error = cJSON_GetObjectItemCaseSensitive (payload, "error");

          if (cJSON_IsObject (error))
            detail = cJSON_GetObjectItemCaseSensitive (error, "message");
          if (!cJSON_IsString (detail))
            detail = cJSON_GetObjectItemCaseSensitive (payload, "message");
        }
      if (cJSON_IsString (detail))
        {
          char safe[MAX_LINE];

          sanitize_data_text (safe, sizeof (safe), cJSON_GetStringValue (detail),
                              strlen (cJSON_GetStringValue (detail)));
          print_formatted ("error: AI endpoint returned HTTP %d: %.200s\n", status, safe);
        }
      else
        print_formatted ("error: AI endpoint returned HTTP %d\n", status);
      cJSON_Delete (payload);
      return -2;
    }
  if (chunked)
    {
      char *original_body = *body;
      char *source = original_body;
      char *destination = original_body;

      while (source < response + total)
        {
          unsigned long chunk;
          char *next;
          int conversion_error;

          errno = 0;
          chunk = strtoul (source, &next, 16);
          conversion_error = errno == ERANGE;
          if (conversion_error || next == source || (*next != '\r' && *next != ';'))
            {
              *error_number = conversion_error ? ERANGE : EPROTO;
              return -1;
            }
          source = memchr (next, '\n', (size_t)(response + total - next));
          if (source == NULL)
            {
              *error_number = EPROTO;
              return -1;
            }
          source++;
          if (chunk == 0)
            break;
          if (chunk > (size_t)(response + total - source))
            {
              *error_number = EPROTO;
              return -1;
            }
          memmove (destination, source, chunk);
          destination += chunk;
          source += chunk;
          if (response + total - source < 2 || source[0] != '\r' || source[1] != '\n')
            {
              *error_number = EPROTO;
              return -1;
            }
          source += 2;
        }
      if (source > response + total)
        {
          *error_number = EPROTO;
          return -1;
        }
      *response_length = (size_t)(destination - original_body);
      *body = original_body;
    }
  else if (have_content_length)
    *response_length = content_length;
  else
    *response_length = total - (size_t)(*body - response);
  (*body)[*response_length] = 0;
  return 0;
}

static int
connect_endpoint (void)
{
  struct sockaddr_in address;
  int socket_fd;
  struct timeval timeout = { api_timeout, 0 };
  fd_set set;
  int result;
  int error;

  memset (&address, 0, sizeof (address));
  address.sin_family = AF_INET;
  address.sin_port = htons ((uint16_t)api_port);
  if (inet_pton (AF_INET, api_host, &address.sin_addr) != 1)
    {
      struct addrinfo hints;
      struct addrinfo *result;
      int status;

      memset (&hints, 0, sizeof (hints));
      hints.ai_family = AF_INET;
      hints.ai_socktype = SOCK_STREAM;
      status = getaddrinfo (api_host, NULL, &hints, &result);
      if (status != 0)
        {
          /* EAI_AGAIN is a resolver hiccup worth one retry; a name that
             does not exist cannot start existing within the backoff. */
          print_formatted ("error: resolve %s: %s\n", api_host, gai_strerror (status));
          resolve_transient = status == EAI_AGAIN;
          errno = ENOENT;
          return -2;
        }
      memcpy (&address.sin_addr, &((struct sockaddr_in *)result->ai_addr)->sin_addr,
              sizeof (address.sin_addr));
      freeaddrinfo (result);
    }
  socket_fd = socket (AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (socket_fd < 0)
    return -1;
  if (fcntl (socket_fd, F_SETFL, O_NONBLOCK) < 0)
    {
      close (socket_fd);
      return -1;
    }
  result = connect (socket_fd, (struct sockaddr *)&address, sizeof (address));
  if (result < 0)
    {
      if (errno != EINPROGRESS)
        {
          close (socket_fd);
          return -1;
        }
      FD_ZERO (&set);
      FD_SET (socket_fd, &set);
      result = select (socket_fd + 1, NULL, &set, NULL, &timeout);
      if (result <= 0)
        {
          close (socket_fd);
          errno = result == 0 ? ETIMEDOUT : EINTR;
          return -3;
        }
      socklen_t error_size = sizeof (error);

      error = 0;
      if (getsockopt (socket_fd, SOL_SOCKET, SO_ERROR, &error, &error_size) < 0 || error != 0)
        {
          close (socket_fd);
          errno = error != 0 ? error : EIO;
          return -1;
        }
    }
  if (fcntl (socket_fd, F_SETFL, 0) < 0)
    {
      close (socket_fd);
      return -1;
    }
  {
    struct timeval timeout = { api_timeout, 0 };

    if (setsockopt (socket_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof (timeout)) < 0)
      {
        close (socket_fd);
        return -1;
      }
  }
  return socket_fd;
}

static int
transient_network_error (int error)
{
  return error == ECONNRESET || error == ECONNABORTED || error == EPIPE || error == ECONNREFUSED
         || error == EHOSTUNREACH || error == ENETUNREACH;
}

int
transport_post_endpoint_once (const char *request, size_t request_length, const char **response_body, char *response_storage,
                    int *transient, int *retry_after, int final_attempt)
{
  char headers[1024];
  int header_length;
  int socket_fd;
  int receive_status;
  int receive_error;
  int http_status;
  size_t response_length;
  char *body;

  *transient = 0;
  *retry_after = 0;
  response_length = 0;
  body = NULL;
  stream_printed_content = 0;
  stream_active = 0;
  resolve_transient = 0;
  if (api_key[0] != 0)
    header_length = snprintf (headers, sizeof (headers),
                              "POST %s HTTP/1.1\r\nHost: %s:%d\r\n"
                              "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                              "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                              api_path, api_host, api_port, api_key, request_length);
  else
    header_length = snprintf (headers, sizeof (headers),
                              "POST %s HTTP/1.1\r\nHost: %s:%d\r\n"
                              "Content-Type: application/json\r\n"
                              "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                              api_path, api_host, api_port, request_length);
  if (header_length < 0 || (size_t)header_length >= sizeof (headers))
    return -1;
  socket_fd = connect_endpoint ();
  if (socket_fd < 0)
    {
      /* A resolve failure already printed its own line. */
      if (socket_fd != -2)
        print_formatted ("error: connect %s:%d: %s\n", api_host, api_port, strerror (errno));
      if (errno == ETIMEDOUT)
        {
          agent_exit_status = EXIT_TIMEOUT;
          return -EXIT_TIMEOUT;
        }
      if (resolve_transient || transient_network_error (errno))
        {
          *transient = 1;
          network_reconnecting = 1;
        }
      return -1;
    }
  if (network_reconnecting)
    {
      /* The reconnect landed, so the wait goes back to naming the model.
         The TUI drives its border from printed markers, so it needs the
         transition spelled out; every other mode's heartbeat picks the
         plain wording up on its next tick. */
      network_reconnecting = 0;
      if (ui_mode)
        print_formatted ("[AI reconnected]\n");
    }
  if (write_all (socket_fd, headers, (size_t)header_length) < 0 || write_all (socket_fd, request, request_length) < 0)
    {
      print_formatted ("error: send request: %s\n", strerror (errno));
      close (socket_fd);
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT)
        {
          agent_exit_status = EXIT_TIMEOUT;
          return -EXIT_TIMEOUT;
        }
      if (transient_network_error (errno))
        {
          *transient = 1;
          network_reconnecting = 1;
        }
      return -1;
    }
  receive_status = receive_response (socket_fd, response_storage, MAX_RESPONSE, &response_length, &body,
                                     &receive_error, &http_status, retry_after);
  close (socket_fd);
  if (receive_status == -2)
    {
      if (http_status == 429 || http_status >= 500)
        *transient = 1;
      return -1;
    }
  if (receive_status == -5)
    {
      /* The stream consumer printed the specific reason; a definitive
         answer or permanent fault needs neither a retry nor a second
         line. */
      return -1;
    }
  if (receive_status < 0)
    {
      /* EPROTO means the response arrived empty or truncated: an empty
         event stream, cut-off headers, or broken framing (-4 is the
         empty-stream form). ETIMEDOUT here is a receive stall: the
         endpoint took the request, then fell silent past the
         quiet-period deadline. Both leave nothing on screen, so
         replaying the request is safe and a transient flake gets the
         retry treatment — a stall is as survivable as a refused
         connection already is. Recovered attempts print only the retry
         notice; the reason line waits for the final failure. */
      int retryable = !interrupted
                      && (transient_network_error (receive_error)
                          || ((receive_error == EPROTO || receive_error == ETIMEDOUT)
                              && !stream_printed_content));

      if (interrupted)
        {
          print_line_break ();
          print_formatted ("[request interrupted]\n");
        }
      else if (!interrupted && (!retryable || final_attempt))
        {
          if (receive_status == -4)
            print_formatted ("error: AI stream ended without content\n");
          else
            print_formatted ("error: receive response: %s\n", strerror (receive_error));
        }
      /* A stall goes fatal only when the attempt budget is spent or
         output already reached the screen — the never-replay rule
         outranks this retry exactly as it outranks the EPROTO retry. */
      if (receive_status == -3 && (!retryable || final_attempt))
        agent_exit_status = EXIT_TIMEOUT;
      else if (retryable)
        {
          *transient = 1;
          /* An empty or truncated stream (EPROTO) and a silent stall are
             server-side flakes: only a transport-level error means the
             network went away. */
          if (transient_network_error (receive_error))
            network_reconnecting = 1;
        }
      /* Never replay a request whose output is already on screen. */
      if (stream_printed_content)
        *transient = 0;
      return agent_exit_status == EXIT_SUCCESS ? -1 : -agent_exit_status;
    }
  (void)response_length;
  *response_body = body;
  return 0;
}

static int
call_endpoint_once (const char **response_body, char *response_storage, int *transient, int *retry_after,
                    int final_attempt)
{
  static char request[MAX_REQUEST];
  size_t request_length;

  if (request_builder (request, sizeof (request), &request_length) < 0)
    {
      print_formatted ("error: conversation exceeds the request limit\n");
      return -1;
    }
  return transport_post_endpoint_once (request, request_length, response_body, response_storage, transient,
                                       retry_after, final_attempt);
}

/* Sleep in slices so Ctrl+C and the interrupted flag stay responsive. */
static int
sleep_slices (int seconds)
{
  time_t deadline = time (NULL) + seconds;

  while (time (NULL) < deadline)
    {
      if (interrupted)
        return -1;
      usleep (100 * 1000);
    }
  return 0;
}

/* Refreshes ~/.ai/backend-heartbeat on the working banner's cadence.
   The fatal-signal handlers record SIGSEGV and friends, but SIGKILL
   cannot be caught and leaves no line anywhere; a stamp that stops
   advancing mid-request is the one trace an uncatchable kill leaves.
   Best-effort by design: the request path never depends on the file. */
static void
touch_backend_heartbeat (void)
{
  const char *home = getenv ("HOME");
  char path[4096];
  int fd;

  if (home == NULL || home[0] == '\0')
    return;
  if (snprintf (path, sizeof (path), "%s/.ai", home)
      >= (int) sizeof (path))
    return;
  /* Own the directory instead of leaning on open_cause_log's startup
     mkdir in ai.c: the stamp must keep advancing regardless of which
     side created ~/.ai first.  EEXIST is the steady state after the
     first touch; any other failure leaves open() below to fail
     quietly, which is the best-effort contract. */
  mkdir (path, 0700);
  if (snprintf (path, sizeof (path), "%s/.ai/backend-heartbeat", home)
      >= (int) sizeof (path))
    return;
  fd = open (path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0)
    return;
  (void) futimens (fd, NULL);
  close (fd);
}

static int
call_endpoint (const char **response_body, char *response_storage)
{
  int attempt;

  for (attempt = 1;; attempt++)
    {
      int transient = 0;
      int retry_after = 0;
      /* The last allowed attempt must surface the failure reason itself:
         no retry notice will follow it. */
      int final_attempt = attempt >= MAX_HTTP_ATTEMPTS;
      int result = call_endpoint_once (response_body, response_storage, &transient, &retry_after, final_attempt);
      int delay;

      if (result == 0 || !transient || attempt >= MAX_HTTP_ATTEMPTS || interrupted)
        {
          if (!wait_loop_owns_output)
            stream_flush_output (result == 0);
          return result;
        }
      delay = retry_after > 0 ? retry_after : 1 << (attempt - 1);
      if (delay > MAX_RETRY_AFTER)
        delay = MAX_RETRY_AFTER;
      if (wait_loop_owns_output && !ui_mode)
        {
          /* The wait loop is driving a status row above the steering
             input: this notice joins it there, later-showing over the
             heartbeat until the next heartbeat or the row's erase.
             Everything else (fallback synchronous call, TUI backend)
             prints directly as its own transcript line. A network-level
             failure says "reconnecting": the TUI keys its border status
             off that word, and the plain heartbeats say it too. */
          char notice[64];

          snprintf (notice, sizeof (notice), "%s in %ds (attempt %d/%d)] ",
                    network_reconnecting ? "[reconnecting" : "[retrying", delay, attempt + 1,
                    MAX_HTTP_ATTEMPTS);
          output_defer_status (notice);
        }
      else
        {
          print_line_break ();
          print_formatted ("%s in %ds (attempt %d/%d)]\n",
                           network_reconnecting ? "[reconnecting" : "[retrying", delay, attempt + 1,
                           MAX_HTTP_ATTEMPTS);
        }
      if (sleep_slices (delay) < 0)
        return result;
    }
}

typedef struct
{
  int result;
  const char *response_body;
  char *response_storage;
  /* A raw body posts verbatim — the context-compaction fold — instead of
     building the live conversation through the registered builder. */
  const char *raw_body;
  size_t raw_length;
} EndpointRequest;

typedef struct
{
  pthread_t worker;
  pthread_mutex_t mutex;
  pthread_cond_t completed_cond;
  int done;
  EndpointRequest request;
} EndpointWait;

static void *
run_endpoint_request (void *argument)
{
  EndpointWait *wait = argument;

  /* First statement: every print this thread makes from here on queues
     for the wait loop's drain, before any of them can race the terminal
     choreography the loop is driving. */
  output_defer_thread (pthread_self ());
  if (wait->request.raw_body != NULL)
    {
      int transient = 0;
      int retry_after = 0;

      /* Single attempt, as the fold's synchronous post before it: the
         fold is internal bookkeeping whose failure falls back to plain
         pruning, so no retry notice defers its reason line. */
      wait->request.result = transport_post_endpoint_once (wait->request.raw_body, wait->request.raw_length,
                                                           &wait->request.response_body,
                                                           wait->request.response_storage, &transient, &retry_after, 1);
    }
  else
    wait->request.result = call_endpoint (&wait->request.response_body, wait->request.response_storage);
  pthread_mutex_lock (&wait->mutex);
  wait->done = 1;
  pthread_cond_broadcast (&wait->completed_cond);
  pthread_mutex_unlock (&wait->mutex);
  return NULL;
}

/* Run one endpoint request on the worker thread while the main thread
   drives the terminal: the live steering poll, the waiting heartbeat,
   the ESC/Ctrl+C unwinding, and the closing request markers all apply,
   whether the body comes from the registered builder or posts verbatim.
   Returns 0 with *response_body pointing into response_storage, or the
   worker's negative error. */
static int
run_endpoint_wait (const char *raw_body, size_t raw_length, const char **response_body, char *response_storage)
{
  EndpointWait wait;
  int create_error;
  void *thread_result;

  memset (&wait, 0, sizeof (wait));
  /* A cancelled request can leave the reconnect flag set mid-backoff;
     the next request starts from a clean slate (its own first connect
     decides again), and the reset happens before the worker exists. */
  network_reconnecting = 0;
  wait.request.response_storage = response_storage;
  wait.request.raw_body = raw_body;
  wait.request.raw_length = raw_length;
  pthread_mutex_init (&wait.mutex, NULL);
  pthread_cond_init (&wait.completed_cond, NULL);
  /* Arm before the thread starts so its first retry decision cannot read
     a stale flag and print directly while the loop prepares the dance. */
  wait_loop_owns_output = 1;
  create_error = pthread_create (&wait.worker, NULL, run_endpoint_request, &wait);
  if (create_error != 0)
    {
      errno = create_error;
      wait_loop_owns_output = 0;
      print_formatted ("error: create AI request thread: %s\n", strerror (errno));
      pthread_cond_destroy (&wait.completed_cond);
      pthread_mutex_destroy (&wait.mutex);
      if (raw_body != NULL)
        {
          int transient = 0;
          int retry_after = 0;

          return transport_post_endpoint_once (raw_body, raw_length, response_body, response_storage, &transient,
                                               &retry_after, 1);
        }
      return call_endpoint (response_body, response_storage);
    }
  live_input_begin ();
  if (live_input_show_prompt)
    live_input_steer_prompt ();
  /* The reasoning phase of a stream emits deltas the scanner discards, so
     the terminal can sit silent for tens of seconds and read as a hang. A
     heartbeat refreshed in place every HEARTBEAT_SECONDS names the wait;
     the first streamed content, the loop exit, or the final notices
     overwrite or erase it. */
  {
    time_t heartbeat_start = time (NULL);
    time_t heartbeat_shown = 0;
    /* Last backend-heartbeat stamp time; 0 stamps on the first poll so a
       request shorter than the interval still leaves a fresh mark. */
    time_t heartbeat_stamped = 0;
    char heartbeat[160];
    char progress[64];

    for (;;)
      {
        int worker_done;

        pthread_mutex_lock (&wait.mutex);
        worker_done = wait.done;
        pthread_mutex_unlock (&wait.mutex);
        if (worker_done || interrupted)
          break;
        live_input_poll ();
        if (stream_active)
          {
            /* Streamed content prints from the row the cursor sits on;
               reclaim the heartbeat's row above the input line before the
               first bytes move the cursor off it. */
            if (stream_available != 0 && !stream_printed_content)
              live_input_heartbeat_erase ();
            stream_flush_output (0);
          }
        /* Print what the request thread queued here, where the heartbeat
           row discipline applies: a retry notice re-shows the status row,
           and a rare fatal line prints below the input line rather than
           tearing the dance open mid-row. */
        output_drain_deferred (live_input_heartbeat_erase, live_input_heartbeat);
        /* Ungated by audience: streamed content and ui_mode both stop the
           banner, but the request keeps running behind either one, and the
           on-disk stamp must keep advancing while it runs -- SIGKILL writes
           no cause line anywhere, so a stamp frozen mid-request is the
           only trace it leaves. */
        if ((long)(time (NULL) - heartbeat_stamped) >= HEARTBEAT_SECONDS)
          {
            touch_backend_heartbeat ();
            heartbeat_stamped = time (NULL);
          }
        if (!stream_printed_content && !ui_mode)
          {
            long waited = (long)(time (NULL) - heartbeat_start);

            /* Threshold, not a modulo on the second count: a modulo needs
               one poll inside each exact HEARTBEAT_SECONDS bucket, so a
               single scheduling stall bridging the bucket dropped the
               heartbeat entirely; the threshold lets the first tick at or
               after the interval show, reading merely late. */
            if (waited - (long)heartbeat_shown >= HEARTBEAT_SECONDS)
              {
                /* The heartbeat hook owns the placement: a dedicated row
                   above the live steering input on a terminal, in place
                   otherwise. While the worker is between attempts after a
                   network-level failure, the wait is a reconnect, not the
                   model thinking. The round/wrap-up segment rides both
                   wordings from the state ai.c publishes per request. */
                round_progress_text (progress, sizeof (progress));
                if (network_reconnecting)
                  snprintf (heartbeat, sizeof (heartbeat), "[AI is reconnecting (%lds%s)] ", waited,
                            progress);
                else
                  snprintf (heartbeat, sizeof (heartbeat), "[AI is working (%lds%s)] ", waited, progress);
                live_input_heartbeat (heartbeat);
                fflush (stdout);
                heartbeat_shown = waited;
              }
          }
        usleep (100 * 1000);
      }
    /* The status row may hold the heartbeat or a retry notice queued by
       the request thread, and either way the closing lines below need the
       row gone: the erase hook no-ops when nothing was shown. */
    if (!stream_printed_content && !ui_mode)
      live_input_heartbeat_erase ();
  }
  live_input_poll ();
  if (!wait.done)
    {
      pthread_cancel (wait.worker);
      pthread_join (wait.worker, &thread_result);
      wait_loop_owns_output = 0;
      stream_flush_output (0);
      /* Whatever the thread queued before the interrupt lands as plain
         lines; the status row above is already cleared. */
      output_drain_deferred (live_input_heartbeat_erase, NULL);
      print_line_break ();
      /* The closing markers pair with the "[AI request active]" banner,
         which only runs with live_input_show_prompt print: a plain -e
         one-shot shows neither, so it is not left with closing markers
         for a state that was never announced. */
      if (live_input_show_prompt)
        {
          print_formatted ("[AI request inactive]\n");
          print_formatted ("[live steering inactive]\n");
        }
      print_formatted ("[request interrupted]\n");
      /* End live input after the closing lines: the queued-steering notice
         it prints must start on its own row, not glue onto a partial
         response tail left mid-line by the flush above. */
      live_input_end ();
      pthread_cond_destroy (&wait.completed_cond);
      pthread_mutex_destroy (&wait.mutex);
      /* The ESC abort leaves agent_exit_status at EXIT_SUCCESS, and a
         plain -0 return would read as success: the caller would parse
         the NULL body as a malformed answer. Report it as the cancelled
         turn it is; ai.c turns that into a kept-alive session. */
      if (esc_interrupted)
        return -EXIT_CANCELLED;
      return -agent_exit_status;
    }
  pthread_join (wait.worker, &thread_result);
  wait_loop_owns_output = 0;
  /* Finish the response, drain the thread's queued notices, and only then
     end live input: the notice that ending prints (a queued steering
     line) must land on its own row below a complete response, not glue
     onto a partial tail the flush left mid-line. Same show_prompt gate as
     the interrupted path above: with no active banner, no closing
     markers. */
  stream_flush_output (wait.request.result == 0);
  output_drain_deferred (live_input_heartbeat_erase, NULL);
  print_line_break ();
  live_input_end ();
  if (live_input_show_prompt)
    {
      print_formatted ("[AI request inactive]\n");
      print_formatted ("[live steering inactive]\n");
    }
  if (wait.request.result == 0)
    *response_body = wait.request.response_body;
  create_error = wait.request.result;
  pthread_cond_destroy (&wait.completed_cond);
  pthread_mutex_destroy (&wait.mutex);
  return create_error;
}

int
transport_call_endpoint_threaded (const char **response_body, char *response_storage)
{
  return run_endpoint_wait (NULL, 0, response_body, response_storage);
}

/* The context-compaction fold posts its prebuilt body through the same
   wait loop as a model round, so the fold's summarize round trip gets the
   heartbeat, the live steering poll, and the ESC/Ctrl+C unwinding instead
   of a silent block the TUI reads as a stuck idle prompt. Returns 0 with
   *response_body pointing into response_storage, or a negative error the
   caller treats as fold failure. */
int
transport_post_endpoint_threaded (const char *request, size_t request_length, const char **response_body,
                                  char *response_storage)
{
  int printed_before = stream_printed_content;
  int active_before = stream_active;
  int result = run_endpoint_wait (request, request_length, response_body, response_storage);

  /* transport_post_endpoint_once clears both stream flags at entry for
     the request it is about to run, but the fold rides between one
     response's end and the caller's transport_stream_printed_content
     check: without the restore, the response that triggered the fold
     prints a second time under [AI Response]. */
  stream_printed_content = printed_before;
  stream_active = active_before;
  return result;
}

void
transport_set_request_builder (TransportRequestBuilder build)
{
  request_builder = build;
}

void
transport_set_live_input (TransportLiveInputHook begin, TransportLiveInputHook steering_prompt,
                         TransportLiveInputHook poll, TransportLiveInputHook end,
                         TransportHeartbeatHook heartbeat_show, TransportLiveInputHook heartbeat_erase,
                         int show_steering_prompt)
{
  live_input_begin = begin;
  live_input_steer_prompt = steering_prompt;
  live_input_poll = poll;
  live_input_end = end;
  live_input_heartbeat = heartbeat_show;
  live_input_heartbeat_erase = heartbeat_erase;
  live_input_show_prompt = show_steering_prompt;
}
