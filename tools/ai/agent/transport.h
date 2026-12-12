/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_TRANSPORT_H
#define AI_TRANSPORT_H

#include <stddef.h>

/* HTTP transport to the chat endpoint: endpoint configuration, the request
   POST/retry loop, and the SSE stream receiver. All endpoint, request, and
   stream state is module-private.

   The module sends one request body at a time. The body itself is not built
   here: ai.c registers its request builder (build_request, which assembles
   the live conversation) once at startup, and every later request —
   including each retry attempt — is built through it, so a retry sends
   exactly the bytes the first attempt sent.

   While a request runs, the main thread drives the terminal instead:
   ai.c registers its live-input hooks (begin / steering prompt / poll /
   end), which let the user type steering lines while the response streams.
   The compaction summarizer's side request posts its own prebuilt body
   through the threaded entry too, so its wait gets the same terminal
   treatment as a model round. */

/* Endpoint and key configuration, called from configure_environment once at
   startup. Each returns 0, or -1 after printing its own error line. */
int transport_parse_timeout_seconds (const char *text, int maximum);
int transport_configure_endpoint (const char *value);
int transport_set_api_key (const char *key);

/* The API timeout in seconds for connect, send, and receive. */
void transport_set_timeout (int seconds);

/* Read-only views of the configured endpoint, for the startup banner. */
const char *transport_api_host (void);
int transport_api_port (void);
const char *transport_api_path (void);
int transport_api_timeout (void);

/* Whether the last request echoed its response text through the stream
   receiver (so the caller must not print it again from the buffered
   body). Reset at the start of each request attempt. */
int transport_stream_printed_content (void);

/* Build one request body into `request` (capacity bytes) and store its
   length. Returns 0, or -1 when the conversation cannot be represented.
   The signature is build_request's; ai.c registers that function. */
typedef int (*TransportRequestBuilder) (char *request, size_t capacity, size_t *length);

/* Register the request builder. Call once from ai_main before the first
   request; the builder never changes afterwards. */
void transport_set_request_builder (TransportRequestBuilder build);

/* One request attempt with a caller-built body: POST it, receive the
   response (streaming or buffered), and report transient/retry hints.
   Returns 0 with *response_body pointing into response_storage, or a
   negative error (see call_endpoint_threaded for the retry policy).
   final_attempt tells the receiver to print the failure reason itself. */
int transport_post_endpoint_once (const char *request, size_t request_length, const char **response_body,
                                  char *response_storage, int *transient, int *retry_after, int final_attempt);

/* The normal entry: build, POST, and if needed retry with exponential
   backoff (honoring Retry-After, capped), while the main thread drives the
   terminal's live input. Returns 0 with *response_body pointing into
   response_storage (MAX_RESPONSE bytes), or a negative error; -EXIT_* means
   the run should exit with that status. */
int transport_call_endpoint_threaded (const char **response_body, char *response_storage);

/* Post one caller-built body (the compaction summarizer's fold request)
   through the same wait loop: the heartbeat, the live steering poll, and
   the ESC/Ctrl+C unwinding all stay live while it runs, and the request
   markers the TUI turns into its working border print around it. Single
   attempt — a failure simply fails the fold. Returns 0 with
   *response_body pointing into response_storage, or a negative error. */
int transport_post_endpoint_threaded (const char *request, size_t request_length, const char **response_body,
                                      char *response_storage);

/* Live-input hooks for the request window: called by the transport's main
   thread while the request thread works. `steering_prompt` is only invoked
   when show_steering_prompt was set at registration (the ui_mode or
   interactive case). `heartbeat_show` prints the waiting counter the wait
   loop refreshes (steering.c places it above the live input line on a
   terminal, in place otherwise); `heartbeat_erase` reclaims it before
   output that would move the cursor. Register once from ai_main; the hooks
   never change. */
typedef void (*TransportLiveInputHook) (void);
typedef void (*TransportHeartbeatHook) (const char *text);
void transport_set_live_input (TransportLiveInputHook begin, TransportLiveInputHook steering_prompt,
                               TransportLiveInputHook poll, TransportLiveInputHook end,
                               TransportHeartbeatHook heartbeat_show, TransportLiveInputHook heartbeat_erase,
                               int show_steering_prompt);

#endif
