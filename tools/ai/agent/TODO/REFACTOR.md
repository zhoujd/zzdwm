# Refactoring ai.c into modules

ai.c is 6,136 lines holding the whole CLI agent backend: transport, protocol,
session persistence, prompt assembly, jobs, shell execution, tool calls, and
argument parsing. The tree already has the module convention this plan follows:
tool.c, config.c, landlock.c, cJSON.c, editor.c, and tui.c are separate units
with doc-commented headers (see config.h and tool.h). This plan carves ai.c
along the same seams, one green commit at a time.

## Goals

- **No behavior change.** Identical CLI flags, identical request bodies,
  byte-compatible .ai/<name>.jsonl transcripts, identical intervention modes
  (allow / edit / steer / refuse / quit), identical --full-access steering.
- **Every phase leaves the tree green:** `make` builds with -Wall -Wextra
  -Werror, `make test` passes, `git diff --check` is clean.
- **ai.c shrinks to an orchestration core** (main loop, response processing,
  tool dispatch, shared runtime state) under ~1,500 lines; each new module is
  200-900 lines with a single responsibility.

## Non-goals

- No new dependencies (C11 + libc + existing cJSON only).
- No API or protocol changes, no flag renames, no prompt-text rewrites.
- No cosmetic rewrites of code that already works; move code, do not re-draft
  it. Fix style only where -Werror forces it.

## Constraints that shape the mechanics

- **Makefile:** each module needs `OBJ += <name>.o` and its header in
  `HEADERS` (headers are force-fed to the compiler; any header change rebuilds
  all objects - that is fine and intended).
- **PATH_MAX:** musl hides it under a bare -std=c11 unit, so every new header
  that touches PATH_MAX copies the fallback guard from tool.h.
- **version.h stamping:** version.sh stamps date+short-HEAD at build time, so
  the publish rebuild must happen after the last source commit, never before.
- **Tool-call arguments stay a JSON string**, never an object - the encoding
  path (append_tool_call_arguments) is the most guardrail-sensitive code in the
  file and moves late, under tests.
- **Streaming state is volatile and thread-touched** (stream_available,
  stream_flushed, stream_active, plus call_endpoint_threaded); it stays inside
  one module and never leaks into headers as externs.

## Current structure (what moves where)

| ai.c region | Contents | Destination |
|---|---|---|
| L1-289 | includes, macros, Message/Buffer/ToolCall/Skill/Job types, ~200 statics | split across modules (see Shared state) |
| L290-~750 | signal/terminal, print/format helpers, string helpers | util.c |
| L747-~1200 | Buffer append family, UTF-8 helpers (utf8_sequence_length ...) | util.c |
| ~1200-1576 | JSON helpers, message store, skill loading | json.c, message.c, skills.c |
| L1576-3145 | endpoint config (parse_timeout_seconds, valid_host, configure_endpoint, configure_environment), connect/build_request/post/retries/sleep_slices | transport.c |
| L1892-, L203- | session resume/find_newest_session, transcript writes | session.c |
| SSE cluster | stream_append_data ... receive_stream, receive_response | transport.c (stream half) |
| L3177-3241 | call_endpoint_threaded | transport.c |
| L3241-3548 | context/prompt building (read_context_chunk, append_context_*, build_one_shot_prompt, build_prompt_with_attachments) | prompt.c |
| read_line/read_multiline | live input, LiveInput, steering ring | steering.c |
| append_tool_result/output/arguments | tool-history encoding | toolcall.c |
| L3554-3993 | run_command, task_run, build_shell_message, run_shell_prompt, capture_chunk | run.c |
| L3985-4189 | jobs subsystem (job_*, MAX_JOBS, Job table) | jobs.c |
| L4194-4632 | job I/O, command_decision/patch_decision/stop_decision, post_execution_steer, normalize_scoped_path, validate_workspace_command | run.c (with steering.c for I/O) |
| L4635-5521 | process_tool_calls, parse_tool_call, compact_messages, record_usage, process_response | stays in ai.c; parsing moves to toolcall.c |
| L5524-6136 | usage, valid_session_name, parse_arguments, ai_main | cli.c (ai_main stays) |

## Phases

Order is leaf-first: each phase moves code that depends on nothing not yet
moved, so extraction only ever creates one new outward dependency.

### Phase 0 - baseline (no code changes)

- Record `make test` (and `make test-ai` where cc is available) green on the
  untouched tree; save the output as the comparison point.
- Land this document; track progress by ticking phases here (TODO is empty).

### Phase 1 - util.c (string, buffer, UTF-8 helpers) [DONE]

Move: bounded copy/trim/prefix helpers, print/format helpers, the Buffer type
and buffer_append* family, utf8_sequence_length and the other UTF-8 gates.
These are pure functions over caller-owned storage - zero globals move.
util.h exposes only functions; the Buffer typedef lives there.
Gate: build + `make test`.
Done: 13 helpers plus the Buffer typedef and MAX_LINE moved verbatim;
clean build under -Werror, `make test` 208/208, `make test-ai` green,
`git diff --check` clean. One -Werror-only change stayed in ai.c:
copy_skill_field's snprintf uses `%.*s` so -Wformat-truncation can
see the copy cannot run past the field; output is byte-identical.

### Phase 2 - json.c (cJSON wrappers) [DONE]

Move the escape/build helpers that wrap cJSON. Still pure. Gate: build +
`make test`.
Done: copy_json_string moved verbatim (the append_json_* build
primitives already live in util.c from Phase 1, so json.c is the pure
cJSON-wrapper seam); clean build under -Werror, `make test` 208/208,
`make test-ai` green, `git diff --check` clean. Operational note:
launch full-suite runs detached (`setsid ... </dev/null`) - a run left
on the controlling tty gets job-control-stopped by SIGTTIN when the
pty-harness child reads /dev/tty from a background group, which looks
like a hang (one run froze at 50%).

### Phase 3 - jobs.c [DONE]

Move the Job table, job_by_id, print_jobs_status, reap_jobs, job_terminate,
jobs_shutdown, job_spawn. The table statics become module-private; the
dispatcher already calls through a narrow surface. Gate: build + `make test`;
also run `make test-ai` if available (jobs appear in replayed sessions).
Done: JobState/Job/MAX_JOBS and the jobs/job_sequence statics moved; the
seven functions moved verbatim except two seam changes. The dispatcher's
one direct walk over the table (job_status without an id) became jobs_list
in jobs.c — same per-job prints, same listing text, same truncation — so
the table really is module-private now. job_spawn takes (log_root, confine)
from the caller: the dispatcher already computed scope_root, and the
landlock gate reads the same four runtime flags run_command uses, so jobs.c
depends on no ai.c state. MAX_COMMAND moved to def.h (Job.command needs
it); read_log_tail stayed in ai.c (job I/O belongs to run.c, phase 7).
Gates: host -Werror build green, musl static publish green (zhoujd/alpine
rebuilt from docker/dockerfiles/build/alpine.dockerfile — Docker Hub is
unreachable, the linuxcontainers base and Tsinghua mirrors work), suite
208/208 OK against the publish binary, test-ai green, `git diff --check`
clean. Operational notes: (1) host `make test` cannot run after a publish
build — the container's pkg-config flags differ from the host's, so make
rebuilds and tries the host static link, which binutils ld 2.38 rejects
(`-Wl,-w`); run the suites as `python3 test/python/test_agent.py` and
`python3 test/python/test_ai.py` against the publish binary instead. (2) `setsid`
in a foreground call forks and the parent exits 0 at once — the shell
reports the parent's status, not the suite's, and the run keeps going
detached (two overlapping suites did exactly that and had to be killed);
this Bash environment has no controlling tty, so the phase-2 SIGTTIN
hazard does not apply — use a tracked background command and wait for its
completion.

### Phase 4 - session.c [DONE]

Move session_name/session_path/session_file statics, resume_session,
find_newest_session, and the transcript write path. The module owns the
`.ai/<name>.jsonl` format; nothing else may write transcripts. Gate: build +
`make test-ai` (session replay) + `make test`.
Done: the five statics moved behind a function API (session_set_name/
session_named, session_target_set/clear/target, find_newest_session, and the
write family); session_open, session_restart, session_write_line,
session_log_plan, and find_newest_session moved verbatim (mechanically
diffed against the previous commit: only `static` dropped). MAX_NAME,
MAX_PATH, MAX_PLAN, and MAX_SUMMARY moved to def.h. Seam changes, all
behavior-preserving: (1) -S's ".ai/%s.jsonl" target construction folded from
ai_main into session_set_name — the same two snprintfs, and nothing read the
target between parse time and that point. (2) session_rewrite_compacted's
prologue and summary block became session_rewrite_begin/session_log_summary;
the summary builder returns -1 exactly where the inline block did a plain
return, so a build failure still abandons the rewrite before the plan and
message records. (3) session_open's live subagent_depth read became a one-time
session_subagent mirror set right after configure_environment loads
AI_SUBAGENT — no transcript write can precede that point and the flag never
changes afterwards. (4) add_message's two replay gates and resume_session's
bracketing now go through session_replaying ()/session_replay_begin/end.
One -Werror-only change: the --resume length error prints (size_t)MAX_PATH
for %zu — same value, same text. Deviation from the plan text: resume_session
stays in ai.c — it restores records into the message store (messages[],
current_plan, context_summary, add_message), which is core orchestration
state; moving it would need externs or the state module the shared-state
strategy defers. The ownership rule still holds: every transcript byte
funnels through session.c's session_write_line and nothing outside session.c
opens the file for writing; ai.c's only remaining session-file access is
resume_session's read. ai.c's <sys/stat.h> include went with find_newest_
session (dirent.h stays: load_skills_from uses it). Gates: host -Werror
build green, musl static publish green (statically linked, RW GNU_STACK,
GNU_RELRO), suite 208/208 OK against the publish binary, test-ai green,
`git diff --check` clean. One suite run reported a single error; an
immediate re-run of the identical binary was 208/208 OK — tmux/timing flake,
not a regression (test-ai passed both times).

### Phase 5 - transport.c (HTTP + SSE) [DONE]

Move endpoint validation/config (parse_timeout_seconds, valid_host,
configure_endpoint, configure_environment), connect_endpoint, build_request,
transient_network_error, post_endpoint_once, call_endpoint,
call_endpoint_threaded, sleep_slices, and the stream_* / receive_* family with
their volatile statics. All endpoint and stream state becomes module-private.
Gate: build + `make test` (the pty harness exercises the full HTTP loop
against its fake endpoint).
Done: valid_host, valid_header_value, header_equal, the stream_* family
(append_data, dispatch, feed_line, feed_bytes, flush_output, finish),
receive_stream, receive_response, connect_endpoint,
transient_network_error, call_endpoint_once, sleep_slices, call_endpoint,
run_endpoint_request, the SSE preamble (StreamState and its event/data
buffers), and the EndpointRequest/EndpointWait typedefs moved verbatim —
mechanically diffed against the previous commit: only the four export renames
(parse_timeout_seconds, configure_endpoint, post_endpoint_once,
call_endpoint_threaded → transport_*, `static` dropped) and the documented
seam lines differ. The endpoint/stream statics (endpoint, api_host, api_path,
api_port, api_key, api_timeout, resolve_transient, stream_printed_content,
stream_terminated) are module-private. New narrow functions:
transport_set_api_key and transport_set_timeout (the two assignments lifted
out of configure_environment), four read-only getters for the startup banner,
and transport_stream_printed_content (process_response reads it to skip
re-printing a body the stream receiver already echoed). Seams, all
behavior-preserving: (1) build_request stays in ai.c (deviation from the plan
text) and is registered once in ai_main via transport_set_request_builder;
call_endpoint_once builds every attempt — including each retry — through the
hook, so a retry resends exactly the first attempt's bytes. It assembles the
live conversation from the message store; moving it would need externs or a
parameter list longer than the function, the shape the shared-state strategy
forbids. (2) The live-input hooks (begin_live_input, live_steering_prompt,
poll_live_input, end_live_input) are registered once in ai_main via
transport_set_live_input — the editor.h printer/checker precedent. The
ui_mode || !one_shot gate is evaluated once at registration (neither changes
after parse_arguments); the transport's wait loop checks only the cached
flag. (3) configure_environment stays in ai.c (deviation) as the
configuration distributor: it reads AI_* settings and flag overrides, then
calls transport_configure_endpoint, transport_set_api_key, and
transport_set_timeout. (4) begin_live_input became void — its return was
always 0 and the one caller ignored it; the hook typedef is void (*)(void).
MAX_ID, MAX_TOOL_CALLS, MAX_RESPONSE, MAX_TIMEOUT, and DEFAULT_ENDPOINT
moved to def.h (shared with ai.c's store and buffers); MAX_ENDPOINT,
MAX_HOST, MAX_KEY, MAX_HTTP_ATTEMPTS, MAX_RETRY_AFTER, and MAX_REQUEST
became transport-private with unchanged values (mechanically checked).
state.c/state.h created this phase as the plan's single shared-state module:
interrupted and agent_exit_status are set by ai.c's signal handlers and read
in the transport's request loop, so they cross the module boundary as the
sanctioned externs; the volatile sig_atomic_t qualifiers are kept at every
read and write. Six dead includes left ai.c with the moved code
(sys/select.h, sys/socket.h, netinet/in.h, arpa/inet.h, netdb.h, time.h;
pthread.h stays for steering_mutex, poll.h for the live-input and subagent
read loops). Gates: host -Werror build green, musl static publish green
(statically linked, RW GNU_STACK, GNU_RELRO), suite 208/208 OK against the
publish binary, test-ai green, `git diff --check` clean.

### Phase 6 - prompt.c [DONE]

Move SYSTEM_PROMPT, ONE_SHOT_PROMPT, read_context_chunk,
append_context_header/file, append_piped_context, append_attachment_context,
build_one_shot_prompt, build_prompt_with_attachments. Gate: build +
`make test`.
Done: read_context_chunk, append_context_header, and append_context_file
moved verbatim (mechanically diffed against the previous commit: no
differences). SYSTEM_PROMPT and ONE_SHOT_PROMPT moved byte-identical and are
served through prompt_system ()/prompt_one_shot (); conversation_reset's two
seeding calls pass the getters straight into add_text_message. The two
public builders were renamed prompt_build_one_shot /
prompt_build_with_attachments; the four seam lines are the ai.c statics that
became parameters — attachment_paths/attachment_count enter both builders
as paths/count and one_shot enters the one-shot builder as one_shot_mode
(append_piped_context and append_attachment_context thread them down
unchanged). Passing the parse-time attachment list as parameters keeps its
single source of truth in ai.c's argument store and avoids both externs
and a registration copy. MAX_PROMPT_CONTEXT became prompt-private (only
read_context_chunk used it; MAX_INITIAL_PROMPT stays in ai.c for the
prompt buffers). No includes left ai.c: the moving code's stdio, string,
errno, and unistd uses (isatty, STDIN_FILENO) all remain in the live-input
and terminal code. Gates: host -Werror build green, musl static publish
green (statically linked, RW GNU_STACK, GNU_RELRO), suite 208/208 OK
against the publish binary, test-ai green, `git diff --check` clean.

### Phase 7 - steering.c, then run.c [DONE]

steering.c: LiveInput, the steering ring, read_line, read_multiline,
read_interactive_line/multiline, and post_execution_steer's input half.
run.c: run_command, task_run, build_shell_message, run_shell_prompt,
capture_chunk, normalize_scoped_path, contains_outside_path,
validate_workspace_command, and the decision functions
(command_decision, patch_decision, stop_decision, post_execution_steer).
The intervention modes are load-bearing guardrails - move, do not reshape.
Gate: build + `make test` (the harness drives every intervention mode).
Done: landed as one commit (the two modules share the intervention block:
post_execution_steer's decision body sits in run.c while its input half
sits in steering.c, so splitting them across commits would cut the
guardrail mid-body). steering.c: take_steering, queue_live_line,
erase_live_input, read_line, LiveInput and the steering ring with its
mutex, steering_available, and the ten renamed exports (begin/poll/
end_live_input, append_live_steering, clear_steering, multiline_keys_
active, read_multiline, read_interactive_line, read_interactive_
multiline — all now steering_*) moved verbatim, mechanically diffed
against the previous commit: only the renames, the dropped `static`,
the intra-module reader call names, and one signature re-wrap (the
longer steering_read_interactive_multiline name pushed its parameter
list past 100 columns) differ. run.c: capture_chunk, run_command,
self_executable, build_shell_message, run_shell_prompt,
normalize_scoped_path, contains_outside_path, validate_workspace_
command, the four decision functions, and task_run (renamed run_task;
the decision functions and the validator gained the run_ prefix) moved
verbatim, same diff method: beyond the renames only three seam lines
differ — the `(char *) workspace_root` child-argument cast (the module
member is now const char *), the steering_* reader call names, and
run_shell_prompt's tail recording through the registered message sink.
The intervention modes (allow/edit/steer/refuse/quit, 'f'orce, and
post-command steering under --full-access) moved unchanged; the suite
that drives every mode ran 208/208 OK against both the steering-half
intermediate publish binary and the combined publish binary.
state.c/state.h gained one_shot, ui_mode, and full_access: the
live-input hooks are void (*)(void) so one_shot cannot cross as a
parameter, the decisions write full_access ('f' answers, /force), and
run_task reads ui_mode; volatile stays only on the two signal-written
flags. ToolKind and ToolCall moved verbatim to tool.h one phase early
(plan: phase 8) because run.h's decision signatures need the complete
type; phase 8 reuses them there. CAPTURE_SIZE and MODEL_OUTPUT_SIZE
moved to def.h (shared by ai.c's buffers and run.c). MAX_STEERING_
LINES and the ring types are steering-private; workspace_directory/
workspace_root, command_timeout, landlock_enabled, and shell_direct are
run-private, distributed through four narrow registrations plus one
getter: run_set_workspace (ai_main, after the chdir guard),
run_set_timeout and run_set_landlock (configure_environment, the
transport_set_timeout precedent; ai.c keeps its own copies for the
job_spawn Landlock gate and banner reads), run_set_message_sink
(ai_main registers shell_message_sink wrapping add_text_message, the
editor.h precedent), and run_shell_direct for the job_spawn gate. The
transport's live-input hooks now register the steering functions with
the ui_mode || !one_shot gate still evaluated once at registration;
interrupt_is_pending stays in ai.c behind editor_set_interrupt_
checker. Seven dead includes left ai.c with the moved code (fcntl.h,
poll.h, pthread.h, sys/wait.h, ctype.h, sys/types.h, and libgen.h,
which was already dead), leaving dirent/errno/limits/signal/stdint/
stdio/stdlib/string/stdbool/termios/unistd. ai.c went from 3,843 to
2,732 lines. Gates: host -Werror build green, musl static publish
green (statically linked, RW GNU_STACK, GNU_RELRO), suite 208/208 OK
against the publish binary, test-ai green, `git diff --check` clean.

### Phase 8 - toolcall.c [DONE]

Move ToolCall/ToolKind, parse_tool_call, append_tool_result,
append_tool_output, append_tool_call_arguments (the JSON-string guardrail),
and the skills loader if it has not landed earlier. Gate: build +
`make test`; manually verify a malformed tool call still surfaces verbatim.
Done: ToolKind/ToolCall had already moved to tool.h in phase 7 (run.h's
decision signatures need the complete type); Skill and its dimension
macros (MAX_SKILL_NAME, MAX_SKILL_DESC, MAX_SKILL_BODY, SKILLS_DIR)
joined them there so the catalog lookups can hand entries to ai.c's
consumers; MESSAGE_SIZE moved to def.h (shared by the store and the
moved encoders); MAX_SKILLS (64) became toolcall-private. toolcall.c:
copy_skill_field, read_skill, skill_defined, load_skills_from (all
private), load_skills → toolcall_load_skills, find_skill →
toolcall_find_skill (returning const Skill * — the module owns the
table, and handle_skill_command's local became const to match),
append_tool_result → toolcall_append_result, append_tool_output →
toolcall_append_output, append_tool_call_arguments →
toolcall_append_call_arguments, parse_tool_call → toolcall_parse —
moved verbatim, mechanically diffed against the previous commit: only
the module prefixes, the dropped `static`, the const return, and the
two sink lines differ (append_tool_result and append_tool_output end
`return tool_message_sink (json, buffer.length);` where they ended
`return add_message (json, buffer.length, ROLE_TOOL);` — the role
constant moved into the registered sink, the shell_message_sink
precedent). The JSON-string guardrail is untouched: arguments are
re-encoded as an argument object, escaped, then escaped again for the
enclosing message string, and a malformed call still parses into a
visible rejected call (valid stays 0) rather than being dropped.
Seams, all behavior-preserving: (1) toolcall_set_tool_message_sink
registered once in ai_main (tool_message_sink wraps add_message with
ROLE_TOOL fixed — the run.c message-sink pattern). (2) The skills
consumers stay in ai.c per the plan's letter (the loader moves, not
the subsystem): add_skills_message and the /skills listing read the
catalog through toolcall_skill_count/toolcall_skill_at (jobs.c-style
accessors; one `const Skill *skill = toolcall_skill_at (index)` local
replaces the direct table index in add_skills_message's listing loop),
and handle_skill_command looks up through toolcall_find_skill.
add_assistant_response stays in ai.c (the plan does not list it) and
calls toolcall_append_call_arguments for the wire-side re-encode.
dirent.h left ai.c with the loader. ai.c went from 2,732 to 2,346
lines. Gates: host -Werror build green, musl static publish green
(statically linked, RW GNU_STACK, GNU_RELRO), the malformed-argument
tests run by hand against the host build (both green: the rejection
reaches stdout and the tool result carries "malformed" to the model in
the next request), suite 208/208 OK against the publish binary,
test-ai green, `git diff --check` clean.

### Phase 9 - cli.c and the monsters [DONE]

Move usage, valid_session_name, parse_arguments to cli.c. Then decompose in
place, one commit each:

- **process_tool_calls (453 lines)** -> a table of per-tool handlers
  (terminal, plan, read_file, list_dir, apply_patch, start_job, job_status,
  stop_job, task) plus shared pre/post logic.
- **ai_main (383)** -> flag-group helpers matching cli.c's parsing groups.
- **parse_arguments (173), parse_tool_call (148), task_run (147),
  run_command (147)** -> extract the cohesive inner blocks.

Gate per commit: build + `make test`.
Done: four commits. (1) "AI: extract the command-line surface into
cli.c" (ea6de85): usage, valid_session_name, and parse_arguments →
cli_parse_arguments moved verbatim behind seven getters
(cli_workspace_directory, cli_model_override, cli_exec_prompt,
cli_timeout_override, cli_no_shell, cli_session_continue,
cli_session_resume_path) — the module keeps the parsed values private
and ai.c reads them through the getters, no new shared variables. One
seam: -f's attachment queue also grows at runtime (/file and @) and
drains after each prompt, so the array stayed in ai.c and the parser
appends through the registered collector (cli_set_attachment_collector,
the jobs.c sink pattern); ai_main registers collect_attachment before
parsing. def.h gained VERSION "1.0". ai.c went 2,346 → 2,122.
(2) "AI: split process_tool_calls into a per-tool handler table"
(c7ca35a): a uniform ToolHandler (ToolCall *call, const char
*scope_root, char *steer), nine handlers whose bodies are the original
if/else blocks moved verbatim (calls[index]. → call->, &calls[index] →
call, sizeof (steer) → MAX_COMMAND, continue; → return 0;), the capture
buffer hoisted from function-static to file-static output (same BSS
slot, same nothing-persists-between-calls contract), and a kind-keyed
table with the shared pre/post logic kept in the loop (malformed and
unsupported reporting, steering_append, the HUMAN STEERING message).
Dispatch is equivalent by construction: supported is
kind != TOOL_UNKNOWN, so the table covers exactly the old chain, and
the terminal tail's dead !valid/!supported branches moved to the loop
where they were already reachable. (3) "AI: split ai_main startup into
flag-group helpers" (5a212c5): setup_terminal, enter_workspace,
build_one_shot_prompt, setup_runtime, print_startup_banner,
open_session — the original ai_main regions in the original call order
(seams: return 2/return 1 → return -1 with ai_main mapping back,
sizeof (prompt) → capacity, struct sigaction action moved into
setup_runtime, the two !one_shot banner wrappers folded into
print_startup_banner, the transcript-persistence comment moved onto
open_session). (4) "AI: extract the cohesive inner blocks of the parse
and spawn functions": the plan's four named functions had all moved in
earlier phases but kept their inner blocks, so this commit decomposed
them where they now live: cli.c's value-taking flag bodies became seven
parse_<flag>_flag helpers taking (argc, argv, &index) — ++*index and
argv[*index] are the only textual seams — toolcall_parse's name→kind
chain became classify_tool_call and its per-kind argument blocks became
six parse_*_arguments handlers that each own the parsed cJSON object
(deleting it before returning) and set call->valid, and
run_command/run_task's `if (child == 0)` blocks became
spawn_command_child/spawn_task_child, which never return (exec, with
_exit (127) as the failure path); null_fd moved into the spawn helper
with the rest of its declarations. Every move was verified mechanically
— stripped-line comparison against the parent commit: VERIFY OK for the
six ai.c helpers, the nine tool handlers, and the three modules' inner
blocks. Gates, every commit: host -Werror build green, musl static
publish green (statically linked, RW GNU_STACK, GNU_RELRO), CLI smokes
(--version, --bogus, -S a/b, -C /nonexistent, -t bad, -m value
chaining, -e duplicate, --resume/-S exclusion), suite 208/208 OK
against the publish binary, `git diff --check` clean. Follow-up in the
same phase: the skills catalog moved out of toolcall.c into skill.c
(the catalog is a feature — loader, budget, system-prompt
advertisement, /skills, /skill — and toolcall.c was only its landlord):
Skill and its four dimension macros (MAX_SKILL_NAME, MAX_SKILL_DESC,
MAX_SKILL_BODY, SKILLS_DIR) moved from tool.h to skill.h;
toolcall_load_skills → skill_load_skills, toolcall_find_skill →
skill_find, toolcall_skill_count → skill_count,
toolcall_skill_at → skill_at (the table counter renamed skill_total so
the accessor could take the module-prefixed name); MAX_SKILLS (64)
stays skill-private; dirent.h left toolcall.c with the loader. Moved
verbatim — stripped-line sequence check against the parent commit: OK,
the only deltas are the four renames and the new doc comments. ai.c
renamed its 12 call sites; everything else is untouched.

Second follow-up, also requested as a feature module: the message store
moved out of ai.c into msg.c. The store has no direct cross-module users
(everything outside ai.c already goes through registered sinks), so the
cut takes the whole entangled cluster: messages/message_count, the
Message struct and MsgRole enum (moved tool-side typedefs to msg.h),
MAX_MESSAGES/MAX_SUMMARY_REQUEST/COMPACTION_MIN_ROUNDS (now msg-private;
ai.c kept no copies), the pinned plan/summary statics, the usage
counters, and quote_undecodable_bytes, oldest_drop_range,
drop_oldest_message → msg_drop_oldest, session_rewrite_compacted,
add_message → msg_add, add_text_message → msg_add_text, resume_session →
msg_resume, record_plan → msg_set_plan, record_usage →
msg_record_usage, print_usage_summary → msg_print_usage_summary,
compact_messages → msg_compact. New seams: msg_count/msg_at read access,
msg_clear (conversation_reset's state reset), msg_shed_last_user (the
failed-request prompt shedding), msg_note_compaction (the /compact
rate-limit stamp), msg_append_context (build_request's trailing
summary/plan injection — the blocks moved whole), msg_set_model (msg.c
keeps its own copy of the model name for the internal summarize
request; ai.c syncs it in configure_environment and /model), and
msg_plan_active (handle_plan's result text). ai.c keeps
conversation_reset (it calls prompt_*/skills), build_request (model +
tools JSON), add_skills_message, add_workspace_message, and the sinks.
Moved verbatim — per-function stripped comparison against the parent
commit: OK for all 13 functions, the only delta is msg_compact's
`model` → msg_model read. ai.c shrank 2239 → 1766 lines.

### Phase 10 - final gates and publish [DONE]

- `make clean && make test` and `make test-ai` (full suite).
- `./build.sh -p` (musl, static); verify with `file` (statically linked) and
  `readelf -lW` (RW GNU_STACK, GNU_RELRO).
- `git diff --check`.
- Commit the source changes, **rerun build.sh -p**, copy ai to
  libexec/ai/ai, commit as "Update libexec/ai/ai". Never commit
  tools/ai/agent/ai itself. Update README.md if module layout is described
  there; retire this document or keep it as the ticked record.

Done: suite 208/208 (one rerun after a mid-suite binary rebuild made
test_static_nx_and_relro fail on a dynamic ./ai — environmental, all
behavioral tests passed both runs). Publish build stamped git-300eb13:
statically linked, RW GNU_STACK, GNU_RELRO; BinaryTests and the
test_ai.py replay pass against it; `Update libexec/ai/ai` (a5d5463)
ships it. README.md describes no module layout, so no update was
needed; this document stays as the ticked record.

Definition-of-done note: the plan aimed at ai.c under ~1,500 lines;
it lands at 1,766. Every cohesive cluster has been extracted (util,
json, jobs, session, transport, prompt, steering, run, cli, editor
stays, tool, skill, toolcall, msg, landlock, config, state); what
remains in ai.c is genuinely ai_main-owned state (model, timeouts,
workspace, attachment queue, terminal handling) and the interactive
loop. The residual size is the price of the no-behavior-change
constraint on a 2,200-line starting point; further shrinkage would
mean splitting the REPL loop itself, which is one cohesive function
by design.

## Round two

The closing prediction held: feature work (jobs, tasks, memory, lisp,
ask_user, /export, skills, per-request context pins) grew ai.c back
to 2,986 lines by 2026-12-17, with ai_main at 596 and build_request
at 276. TODO/slim-ai-core.md drives round two against the same
definition of done, one supervised run per phase, supervisor-gated.

### Round two, phase 1 - export.c [DONE]

export_copy_capped, export_tool_result, and export_conversation
moved verbatim; export.h exposes export_conversation only (its one
caller, the /export command in ai.c), the other two stay static.
export.o joined the Makefile OBJ list and export.h the HEADERS.
ai.c: 2,986 -> 2,782 lines.

Done: assigned run slim-ai-p1 landed the move at round 22 (first
patch after a ~15-round anchor survey: deleting ai.c lines stales
the ai.c:NNN citations other TODO docs carry, and the pin lint gates
the suite) and then died of context exhaustion at round 27 (compact
x8, empty final response, ~23 folds) before its suite or bookkeeping;
the supervisor took the closeout. Gates by hand: anchor re-points in
add-working-round-progress.md (2847->2645, 2933->2731, the constructs
shifted by exactly the 202 deleted lines), lint OK (237 anchors), full
suite 8/8 groups green (453 tests), musl publish -Werror clean with
export.o linked.

### Round two, phase 2 - dispatch.c [DONE]

process_tool_calls moved verbatim except its entry: renamed
dispatch_tool_calls, it gains workspace_root and current_directory
parameters so the scope_root line computes unchanged, and the
ai.c call site passes both roots. Every handle_* function,
print_patch_text, drain_task_slots, note_command_reads, and the
dispatch-only helpers (read_log_tail, append_bounded_output, the
capture buffer) moved verbatim. dispatch.h exposes
dispatch_tool_calls plus four seam functions; dispatch.o and
dispatch.h joined the Makefile. ai.c: 2,782 -> 1,822 lines.

Seams, per the no-extern policy: patches_applied is now
dispatch-private behind dispatch_reset_patches and
dispatch_patches_applied (conversation_reset and the wrap-up
notice in ai.c); the fixed run config (command_timeout,
landlock_enabled, subagent_depth) arrives once at setup through
dispatch_configure; the /ask toggle mirrors live through
dispatch_set_ask_enabled, called at setup and at each toggle site;
full_access needed no seam — it is the state.c extern (state.h),
so dispatch.c includes state.h. sys/stat.h joined the prologue for
the stat/S_ISREG uses the span already carried.

Done: three delegated runs stalled identically — a fresh run
(killed at round 21, zero patches), a --continue steer on it
(killed at round 3, twelve folds of inherited transcript debt),
and a fresh run with a forcing directive (killed at round 13) —
each read the whole 960-line span and folded nearly every round
without landing a patch, so the supervisor took phase 2 by hand.
Gates by hand: every ai.c:NNN citation in TODO/ re-pointed at its
construct — the docs carry their own vintage drift (handle_ask_user
had drifted from 1462 to 1607 before this move), so each was
verified against the current tree rather than shifted mechanically;
14 docs touched, in-span cites re-pointed into dispatch.c (e.g.
1462-1478 -> dispatch.c:892-908, 1484 -> dispatch.c:769-771),
above-span cites to the current ai.c lines (2645 -> 1685). Lint OK
(237 anchors), full suite green, musl publish -Werror clean with
dispatch.o linked.

### Round two, phase 3 - request.c [DONE]

build_request, add_skills_message, add_workspace_message, and
add_memory_message moved verbatim; the only span change is the
dropped static on the four now-public functions (export.c's
precedent — conversation_reset in ai.c still calls the three
context pins on /new, and setup_runtime registers build_request
with transport_set_request_builder unchanged). request.h exposes
all four plus the seam pair; request.o and request.h joined the
Makefile. ai.c: 1,822 -> 1,464 lines, under the round's 1,500 cap
for the first time since REFACTOR.md round one.

Seams, per the no-extern policy: the run config build_request
reads (model, thinking_effort, streaming_enabled,
subagent_depth, ask_user_enabled) and the two roots
add_workspace_message reads arrive once at setup through
request_configure — every value settles in configure_environment
and enter_workspace before setup_runtime calls it, and the
module's copies are same-named statics so the span stays
byte-verbatim. The roots are ai.c arrays whose contents never
change after enter_workspace, so request.c copies the pointers,
not the storage. Two values mutate live: ask_user_enabled at /ask
and model at /model, so request_set_ask_enabled and
request_set_model mirror them at setup and at each command site,
the dispatch_set_ask_enabled precedent. The /model seam was found
by the suite, not the audit — the startup-only survey (all five
statics settle before setup_runtime) missed that /model rewrites
the array mid-session, and
test_model_command_switches_model_for_next_request failed on the
first suite run until the mirror landed; every other seamed value
(thinking_effort, streaming_enabled, subagent_depth, the roots)
has no runtime writer.

Done: a fourth delegated run — a fresh one with the anchor
discipline stated up front — stalled identically (56 rounds,
compacted ×12, zero patches, died mid-response at the context
floor after announcing the move it never made), so the supervisor
took phase 3 by hand; the compiler needed exactly one seam fix
beyond the designed one (the static drop). Gates by hand: every
ai.c:NNN citation in TODO/ re-pointed at its construct, 12 docs
touched, in-span cites re-pointed into request.c (e.g. 514-531 ->
request.c:189-206, 663-681 -> request.c:338-356), below-span
cites to the current ai.c lines (1406-1423 -> 1047-1064); the
arithmetic shift disagreed with the constructs by up to 7 lines
(the seam insertions), so every cite was grepped, not computed.
Lint OK (240 anchors), full suite green, musl publish -Werror
clean with request.o linked.

### Round two, phase 4 - ai_main decomposition [DONE]

ai_main split in place: 596 -> 179 lines. Two startup stages
(prepare_conversation: arguments, terminal and editor plumbing,
the environment, the workspace, -S's binding, START_NEXT or an
exit status; start_lisp_and_session: the one-shot prompt, the
runtime, the Lisp plugins, the session file and its -l
follow-ups), one turn engine (run_conversation_turn, 148 lines,
returning TURN_NEXT for the old loop-level continue, TURN_DONE
for the normal tail, and any other value as ai_main's exit
status), and fifteen command handlers moved verbatim with doc
comments at the new boundaries — the /undo usage error's
continue became a return, and each handler's loop-level continue
stays in ai_main's dispatch chain. process_response and
configure_environment stayed as the brief allowed.

Done by the assigned run slim-ai-p4: the code landed across its
first fifty rounds, including one regression its own suite job
caught mid-flight (the --list/--prune verbs falling through into
the conversation after the startup split) and the run fixed
before dying — then the run treadmilled in the tail (round 64,
compacted ×14, context floor 12.9k, dead on an endpoint timeout
with its suite job and bookkeeping unfinished), the phase-1
shape: code landed, supervisor takes the gates. One convention
slip: its suite logs went to an untracked .testlogs/ inside the
repo instead of /tmp; removed before the supervisor's gates.
Gates by hand: build clean, lint OK (242 anchors), full suite
green, musl publish -Werror clean (542,384 bytes); the
in-place split dissolved the ai_main region, so every TODO cite
below it was construct-verified and re-pointed again (the /undo
block 980-1046 -> handle_undo_command 1216-1271, the round
publishes 1327/1413 -> 989/1066, the lisp setup 919-933 ->
1179-1193, the /force and /quiet shape 1047-1064 -> 1468-1483).

Residuals, recorded in the brief's Status: ai.c is 1,592 lines —
the in-place decomposition adds ~127 lines of signature and
comment glue, so the file sits 6% over the ~1,500 cap even as
ai_main itself dropped to 179; ai_main (179) and build_request
(275, in request.c) stay over the ~150 function cap. A
commands.c extraction for the handlers, or a build_request
split, would close each; both are follow-up briefs, not this
round's scope.

## Shared state strategy

ai.c carries ~200 statics. Policy per phase:

1. **Module-owned, module-private** wherever possible (jobs table, session
   paths, stream state, endpoint config) - the config.c pattern: statics plus
   a narrow function API, no externs.
2. **Genuinely cross-cutting runtime flags only** (interrupted,
   agent_exit_status) go into one small state module with a
   `<state>.h` declaring them; `interrupted` is a volatile sig_atomic_t
   written from a signal handler, so its declaration and every read site keep
   the volatile qualifier exactly.
3. Never pass a "context god struct" - it would freeze today's accidental
   coupling into an API. Modules take explicit parameters, as tool.c already
   does with (root, path, result).

## Mechanics for every extraction

1. Create `<module>.c` with the moved functions, unchanged.
2. Create `<module>.h` with the AI_<MODULE>_H guard, a block comment per
   prototype stating semantics, failure mode, and return codes (config.h /
   tool.h style), and the PATH_MAX guard if needed.
3. Delete the code from ai.c, include the header, add the .o and header to the
   Makefile.
4. Turn statics that cross the boundary into module-private state behind new
   functions - not externs.
5. `make` clean under -Werror (watch for unused-parameter and
   missing-prototypes fallout), then `make test`.
6. One commit: "Refactor ai.c: extract <module>".

## Highest-risk areas (why the order is what it is)

- **append_tool_call_arguments / tool-call encoding** - the JSON-string rule
  and the keep-malformed-args-visible rule; moved late (phase 8) so the test
  harness is the only change-witness.
- **Session replay format** - session.c moves only after test_ai.py is
  confirmed runnable, because it replays transcripts byte-for-byte.
- **Threaded streaming + signal handler flags** - volatile state and EINTR
  loops in transport.c and the interrupted flag; the pty harness's
  interrupt test covers the signal path.
- **Intervention decisions** - moved as a block so allow/edit/steer/refuse/
  quit and post-command --full-access steering stay together.

## Definition of done

- ai.c under ~1,500 lines, no function over ~150.
- Every module has a doc-commented header, module-private state, and no
  externs except the single state module.
- Full suite green, musl static publish binary rebuilt after the final
  commit, libexec/ai/ai updated, this document ticked.
