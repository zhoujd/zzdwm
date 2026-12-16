# ai

`ai` is a compact, static Linux agent for OpenAI-compatible chat
completion endpoints. It keeps a multi-turn conversation, exposes a shell
tool, file tools, a structured task-state tool, and a question channel
(`ask_user`) to the model, and keeps a human at every command boundary.

## Build

`build.sh build` (or `-b`) builds an unstripped debug binary for gdb:

```sh
tools/ai/agent/build.sh -b
```

Build the release agent and optional ncurses TUI with:

```sh
make -C tools/ai/agent ai
```

`build.sh -b` passes `DEBUG=yes` to make (`make -C tools/ai/agent DEBUG=yes ai`
is the direct equivalent), which swaps `-Os` for `-g -O0` and drops the
link-time strip while keeping the static link and the hardening flags, so the
debugged binary has the same shape as the shipped one. Modules compile to
objects, and the makefile records the build flags in `.build-flags`; toggling
`DEBUG` (or changing any flag) rebuilds every object instead of mixing
compilations.

Linking against glibc with `-static` makes `ld` warn that `getaddrinfo` needs
the linking glibc's NSS shared libraries at runtime. The makefile adds
`-Wl,-w` on static links only, so that known and accepted caveat stays out of
otherwise-clean build output; the Alpine musl publish builds raise no such
note.

Run `tools/ai/agent/ai tui`. It launches the backend in `--ui` mode and
renders three windows: shared AI/user thoughts, AI command status/output, and
a keyboard input box. Pass `-C dir` to the TUI to start in a scoped workspace,
`-f <file>` to preload context into the first prompt, `-l <file>` to evaluate
a Lisp startup file, `-m <name>` to override `AI_MODEL`, `--think <level>` to
override `AI_THINKING` for the run (`off`, `low`, `high`, or `max`, matched
case-insensitively, with `off` sent as `reasoning_effort: none` and any other
value rejected before the first request), and `--quiet` to
fold command output from the start
(`/quiet` toggles it at runtime; `F2` still hides the whole command pane).
Streamed response text paints into the thoughts pane as
the deltas arrive — including the still-incomplete last line — instead of
waiting for each line to finish; decision prompts are the exception, their
fragments held back so a prompt split across a read boundary never paints
raw `[a]llow, [e]dit,` text into a content pane. Two `F1` or `Ctrl+C` presses within two
seconds quit (`C-Q` always does, in one press); the prompt box title names
the gesture and swaps to `F1/C-C again within 2s quits` while a pair is
pending, and any other key starts the pair over — so a mis-hit `F1` beside
`F2`/`F3` costs a hint, not the session. While a request or command runs,
`ESC` interrupts it — the interrupt is reported in the thoughts pane and the
session continues, unlike the `C-C` quit pair.

Run the same multiline editor standalone with:

```sh
tools/ai/agent/ai editor
```

Enter prints the edited text to standard output and exits with status 0;
`C-C`, `C-D` on an empty input, or EOF cancels with status 130, so it can
back shell prompts and capture scripts. An `ai-editor` symlink works too.

Press `PageUp`/`PageDown` to scroll the conversation history.

Run the integration and binary checks with:

```sh
make -C tools/ai/agent test
```

The suite is long and mostly waits: expect roughly twenty to twenty-five
minutes for the full run, with a `[progress]` line every tenth of the way —
visible progress is the sign of a healthy run, so watch the counter rather
than CPU time before calling one slow. Prefer this makefile target over
invoking `python3 -m unittest` directly (the harness relies on its working
directory), and give the run a plain log file rather than a pipe like
`| tail`, which hides the progress lines until exit.

`build.sh test` (or `make test-ai`) runs the session-replay suite, kept out
of `make test` because it compiles patched files with `cc`.

`make test` also builds and runs `test-execpath`, a C harness for
`execpath.c`, the resolver that points a running TUI at its sibling
backend. `/proc/self/exe` cannot be aimed at a chosen target from
outside the process, so the truncation and bounds edges run there
rather than in the Python suite, which covers the deep-directory
end-to-end case instead.

The release build uses the local toolchain: it links `ai` statically when
`cc` can link `ncursesw` that way, and otherwise falls back to a dynamically
linked binary with a note. Each model request runs in a joined worker thread
while the main thread collects live steering; cancellation is coordinated
through one bounded polling loop.

Publish stripped, statically linked `ai` executables built in
the `zhoujd/alpine` Docker image with:

```sh
tools/ai/agent/build.sh publish
```

Override the image with `MUSL_IMG`. `build.sh` also accepts `build` (the
debug build), `release`, `install`, `test`, and `clean`; a bare
`build.sh` prints that list.

Install `ai` into `/usr/local/bin` by default, or another directory with
`DEST`:

```sh
make -C tools/ai/agent install
make -C tools/ai/agent install DEST="$HOME/.local/bin"
```

## Run

```sh
tools/ai/agent/ai
```

For a single request, use one-shot mode:

```sh
tools/ai/agent/ai -exec "summarize this repository"
```

The prompt is sent verbatim, the interactive startup banner is replaced by a
single line naming the build, model, and endpoint (printed before the first
request, so a silent wait shows what it is waiting on), and command approval
remains enabled. Add `--full-access` for unattended one-shot execution. A
system message tells the model the run is one-shot so it makes the
reasonable decision itself instead of ending with a question; `task`
subagents, which are one-shot children, inherit the same notice. When
`ask_user` is armed the notice carries one sanctioned exception: a genuine
blocker may still ask the human mid-run, and when no human is reachable or
the answer is declined, the model picks the safest reasonable course,
states the assumption, and runs to the end. `--no-ask` strips that
exception — the prompt is the only user input and no follow-up answer will
arrive — for pipes, cron, and anything else that cannot pause on an answer.

Attach up to eight text files and/or pipe context while keeping the instruction
last:

```sh
tools/ai/agent/ai -f main.c -f Makefile -e "why won't this link"
printf 'linker output\n' | tools/ai/agent/ai -e "diagnose this failure"
```

One-shot context is assembled as escaped `<file path="...">...</file>` blocks,
then escaped `<stdin>...</stdin>` content, then the prompt. In interactive
mode, attached files are prepended to the first submitted prompt. Combined file
and piped input is limited to 64 KiB and is rejected if it contains a NUL byte.
When stdin is piped, interactive command approval is read from `/dev/tty`;
without an available terminal, approval fails safely unless `--full-access` is
explicitly supplied. An `ask_user` question is answered the same way, and
with no terminal attached the call fails safe too — a soft refusal in the
tool result, not a hang.

One-shot exit codes are `0` for success, `1` for runtime/API/file errors, `2`
for usage errors, `124` for API or command timeout, and `130` for Ctrl+C or
`ESC` interruption.

Structural labels such as user input, AI activity, commands, and errors are
colorized in supported terminals. Set `NO_COLOR` to disable ANSI/ncurses
semantic colors.

Use `-C dir` or `--cwd dir` to resolve and enter a workspace before files,
skills, or commands are handled. Commands that explicitly reference absolute
paths outside that workspace are rejected, including in full-access mode. This
is scope validation, not a sandbox: ambiguous shell constructs and indirect
program actions still require normal approval unless `--full-access` is
explicitly supplied. The startup banner prints `Workspace: <dir>` tagged
`scoped` or `unrestricted` so the mode is visible at a glance; plain `ai` in a
directory stays unrestricted, and only `-C` scopes. The working directory is
also announced to the model in a system message, so relative paths resolve
against a known location.

On kernels with Landlock (5.13+) every approved command under `-C` is
additionally confined by filesystem rules applied after fork and before exec,
so variable expansion, command substitution, and symlinks can no longer reach
outside the workspace even though the command string looked clean. The ruleset
grants the workspace read-write, `/tmp` scratch (no execution or device nodes,
so `mktemp` and compiler temporaries keep working), read-execute on `/usr`,
`/bin`, `/sbin`, `/lib`, `/lib64`, `/etc`, `/proc`, and `/dev` (plus write on
`/dev/null`); everything else — including `$HOME` — is inaccessible. The
banner prints `Sandbox: landlock rules + lexical path filter` to confirm
enforcement; on unsupported kernels it degrades to the lexical filter with a
one-time warning, and `AI_LANDLOCK=0` opts out entirely. Approval of each
command is still required as usual: Landlock bounds what runs, the human
still decides whether it runs.

Use `-t <seconds>` or `--timeout <seconds>` to bound every terminal command
for one run; `0` disables the limit. It overrides
`AI_COMMAND_TIMEOUT_SECONDS` (default 600). On expiry the command's process
group receives SIGTERM, then SIGKILL after a grace second, the session
continues, and the model receives `[command timed out ...]` plus whatever
output was captured, so it can react instead of stalling the loop.

Sessions are opt-in: a plain run is ephemeral — no transcript is written and
no `.ai/` directory is ever created, so scratch workspaces, read-only trees,
and `git status` stay clean. `-S <name>` (or `--session <name>`) persists the
conversation to `<workspace>/.ai/<name>.jsonl`: non-system messages
(including bounded tool results and task-state records) are appended one JSON
object per line, flushed and synced per message. The name must be a plain
filename part of 1 to 128 bytes — anything containing `/`, or the entries
`.` and `..`, is a usage error, since the name becomes a file under `.ai/`.
`--continue` replays a saved session before the first request — with
`-S <name>` that session, without it the most recently modified `.jsonl`
under `.ai` (a legacy `session.jsonl` counts) — and `--resume <file>` resumes
a specific transcript and keeps appending to it; both work in one-shot mode
and are forwarded by the TUI. `-S` and `--resume` are mutually exclusive: a
path already names a session. Replayed messages re-enter the conversation
verbatim through the usual `MAX_MESSAGES` pruning window, the active task
state (plus a legacy plan recorded by the retired `plan` tool, replayed
read-only) and a compacted summary are restored, a torn final
line from a crash is skipped rather than fatal, and `--continue` with no
saved session starts fresh — still recording when `-S` named one, ephemeral
otherwise. `/new` restarts the transcript, so a later
`--continue` replays what was on screen rather than replaced context.

`ai --list` — `ai tui --list` does the same before the interface starts —
prints one line per saved transcript under `.ai`, newest first: the name,
mtime, size, and a buffered line count, with the legacy `session.jsonl`
competing like any other file and non-`.jsonl` neighbors left out; an
empty history prints a quiet no-sessions note. `ai --prune <days>` (or
`ai tui --prune <days>`) deletes transcripts older than a whole number of
days — bare `30` or `30d`, nothing finer — after a y/N confirmation read
from the terminal, so piped input can never confirm a deletion; with no
controlling terminal it refuses instead of blocking. Both verbs run after
`-C` resolves the workspace, exit before any conversation or session file
exists, and stand alone against `-S`, `--continue`, and `--resume`.

`/export [file]` writes the live conversation as readable Markdown:
user and assistant turns as `## User` / `## Assistant` sections, each
tool call and its result in one fenced block. The default target is
the session's stem with a `.md` suffix under `.ai`, a `.md` beside an
external `--resume` transcript, or `conversation.md` in the working
directory; an explicit path is used verbatim and an existing file is
overwritten. An empty conversation writes no file and says so.

Configuration is read from four layers in decreasing precedence:
command-line flags, the environment, `~/.ai/config`, and built-in
defaults. The environment carries the same keys either way:

* `AI_API_URL`: HTTP endpoint or base URL. Default:
  `http://127.0.0.1:8090/v1/chat/completions`.
* `AI_MODEL`: model name. Default: `glm-5.3`; `-m` / `--model`
  overrides it for one run.
* `AI_API_KEY` or `OPENAI_API_KEY`: optional bearer token.
* `AI_TIMEOUT_SECONDS`: API timeout, 1--1800. Default: 300.
* `AI_COMMAND_TIMEOUT_SECONDS`: shell timeout, 1--1800. Default: 600;
  `-t` / `--timeout` overrides it for one run (`0` = unlimited).
* `AI_TOOL_ROUNDS`: maximum consecutive tool/model rounds per user task,
  1--1024. Default: 128.
* `AI_WRAPUP_ROUNDS`: advisory wrap-up notices to the model, 0--1024.
  Reasoning models re-think from scratch every round (reasoning is never
  stored), so a complex task can drift into endless information collection
  until the round limit cuts the model off mid-stride with no answer at
  all. Once a turn crosses this many tool rounds the model gets a user
  message asking it to answer from what it already has, and on the last
  round before the limit it is warned that this response is final — a
  tool call there is wasted, because the conversation stops before its
  result could be read. The wrap-up message names a reading-only stall
  when no `search_replace` has landed yet — endless collecting is the exact
  drift this guard exists for. Default: 16; `0` disables both notices.
* `AI_THINKING`: `reasoning_effort` sent with every request — `off`, `low`,
  `high`, or `max` — to bound how deeply the model thinks. `off` sends
  `reasoning_effort: none`, asking the model not to think at all, and an
  unset value leaves the depth to the model's adaptive choice — labeled
  `thinking: auto` in the banner. `--think <level>` overrides it for one
  run; the flag and the variable accept the same four levels, matched
  case-insensitively. Default: unset.
* `AI_STREAM`: stream responses token-by-token over SSE instead of buffering
  them. Default: on; set `AI_STREAM=0` to buffer.
* `AI_LANDLOCK`: enforce OS-level workspace rules (Landlock) on approved
  commands under `-C`. Default: on; set `AI_LANDLOCK=0` to rely on the
  lexical path filter alone.

The same keys can live in `~/.ai/config`, one `KEY=VALUE` per line
(quotes optional, `#` comments and blank lines allowed), so a machine
points every `ai` at its endpoint and model without shell-profile
exports; a duplicate key's last line wins. The environment is
per-invocation and outranks the file, and flags outrank both. A missing
`HOME` or an unreadable file is silently ignored — cron, daemons, and
fresh installs behave as before — while an unknown key, a malformed
line, or an oversized value is a startup error naming the key. The file
can hold `AI_API_KEY` in plaintext, so create it mode 600; the agent
warns when it carries the key and is group- or world-readable.
`OPENAI_API_KEY` (a compatibility fallback) and `AI_SUBAGENT` (an
internal parent-to-child marker) are environment-only and never read
from the file. `ai --init-config` writes the file as a fully
commented template of every key with its default — mode 600 inside a
mode 700 `~/.ai`, private by construction — and exits; it refuses to
overwrite an existing file, and because every line is commented the
fresh template changes no behavior. `ai tui --init-config` does the
same before the interface starts, so it needs no terminal.

Endpoints are plain HTTP over IPv4; `AI_API_URL` hosts may be dotted quads or
hostnames (resolved per request with `getaddrinfo`, first IPv4 address wins).
HTTPS would require a TLS implementation and violate the zero-runtime-dependency
design; use a local gateway or a trusted loopback proxy when encryption is
required.

Transient endpoint failures are retried automatically, in interactive and
one-shot mode alike: HTTP 429 and 5xx responses, and connections that are
refused or reset mid-request, are retried up to 5 attempts with exponential
backoff (1s, 2s, 4s, 8s), honoring an integer `Retry-After` header when the
endpoint supplies one (capped at 60s). A stream that ends without any
content counts as transient too — recovered attempts show only the retry
notice, and the reason line surfaces once if every attempt fails. Other
4xx responses are never retried —
a retry cannot fix a protocol or request error — and a failed attempt mutates
nothing, so the conversation stays intact. Each retry prints
`[retrying in Ns (attempt N/5)]` so the stall stays visible — `[reconnecting
in Ns (attempt N/5)]` when the failure is the network itself, and while the
endpoint stays down the wait heartbeat says `[reconnecting... Ns]` (the
TUI border: `AI is reconnecting (Ns)`) instead of waiting on the model,
flipping back once a connection lands. A stream whose
tokens already reached the screen is never replayed: once any output is
visible, the attempt is final.

Responses stream token-by-token when the endpoint answers with
`text/event-stream`: the request asks for `stream`, content deltas print
under `[AI Response]:` as they arrive, and the first text appears in about one
round-trip instead of after the whole reply buffers. Deltas are reassembled
into the same message the buffered path parses, so tool calls, session logs,
and conversation state are byte-identical; keep-alive comments, `event:` and
`id:` fields are ignored, and a plain JSON reply (streaming declined) falls
back to buffering automatically. Raw stream bytes are scanned and discarded,
never stored: reasoning models can emit megabytes of reasoning deltas before
their first answer token, and only the answer text, tool calls, and usage
counters are kept, so a long stream cannot exhaust the receive buffer. The
API timeout acts as a per-quiet-period limit while streaming — every received
chunk resets it.

Everything the agent prints that comes from outside its own code — streamed
or buffered answers, tool output, endpoint error messages — is display-escaped
rather than written raw: newlines, carriage returns, and tabs pass through,
every other control byte and DEL prints as `\xNN`, and bytes 0x80 and above
pass through as UTF-8. A single raw `ESC ( 0` in an answer leaves the terminal
stuck in the DEC graphics charset, and every later line — from any program —
renders as line drawing until something resets it; escaped, the byte is four
visible characters and cannot reprogram the terminal. The escape is
display-only: the reassembled message, the session log, and tool results keep
the exact raw bytes, so the model sees what the endpoint sent and nothing is
concealed. A tty startup also emits `ESC ( B` and SI once, before the first
byte of output, restoring the ASCII charset a previously run program may have
garbled; a healthy terminal ignores it, and `/refresh` re-applies the same
restore mid-session — with piped or TUI output it reports that there is no
terminal to restore rather than writing control bytes into the pipe.

The request body faces the mirror rule on the way out: the endpoint decodes
it as strict UTF-8 and rejects an undecodable body outright, so every byte
embedded in a message is validated as it is encoded. Valid UTF-8 passes
through untouched, and a byte that cannot decode — a Latin-1 file read by
`read_file`, binary command output, a pipe in another encoding — is quoted
as `\xNN`, the same notation the display and patch errors use, so the model
sees which byte was there instead of a silent replacement. A byte-offset
tail cut that would split one multi-byte character steps to the next
character first, and a session saved before this rule existed has its
stored lines quoted the same way on `--resume`/`--continue`, so an old
transcript cannot replay the failure.

Token usage is reported from the endpoint's `usage` object. The interactive
agent prints one line at exit, and one-shot mode prints it after each round:
`[usage] tokens: 12.4k in / 3.1k out, 7 rounds, context 3.2k` — cumulative
billed prompt and completion tokens summed per round, the model round count,
and the latest request's context size, so prompt growth and the
`MAX_MESSAGES` drop-oldest pruning become visible. Totals accumulate across
`/new` and are omitted when no round succeeded.

Before pruning would delete the oldest message, the agent tries to fold it
into a running summary instead: one buffered, non-streamed summarize request
to the same endpoint, whose reply is pinned as a system message ahead of the
task state so the task thread survives the window. That request rides the
same wait loop as a model round — it announces itself with a `[context]
Folding N message(s)...` line, prints the request markers around itself
(what the TUI turns into its working border), keeps the heartbeat and the
live steering poll alive, and unwinds on ESC or Ctrl+C like any request.
Tool-call pairs still fold and
drop whole. The attempt is rate-limited to roughly once per few rounds, its
tokens join the usage totals, the exit line notes `compacted ×N`, and any
failure falls back to the plain drop-with-a-note — compaction never costs
the session; an ESC spent interrupting a fold never costs it either, since
the fold consumes the gesture instead of leaking it to the idle prompt.
`/compact` folds the older half of the conversation on demand,
and the summary itself is recorded in the session transcript (role
`_summary`) so `--continue` resumes the compacted conversation instead of
the bloat.

A compaction cannot make the model forget what it has already read: every
successful `read_file` and `list_dir` appends one entry to a read ledger
(path and range), capped at the newest 48 entries or ~4 KiB, and the
rendered block rides every later request as a pinned system message after
the summary — `[read this session] cli.c (full), msg.c (lines 1-210),
test_agent.py (offset 3000, limit 450). Do not read these again; earlier
reads are folded into the summary.` It is synthesized per request, never
stored in the window, so pruning and folding cannot drop it by
construction; when a fold does fire, one `SYSTEM NOTICE` line joins the
window pointing the model at the ledger instead of the files it just
lost. The entries are recorded in the session transcript (role `_read`)
so `--continue` restores the ledger alongside the summary, and runs that
never touch the file tools carry no block at all. Reads through the
terminal join the same ledger: each `&&`/`;`/`|`-chained segment whose
first word is `sed`, `grep`, `cat`, `head`, or `tail` notes the
workspace files it names, rendered with the segment that read them —
`notes.txt (cmd: grep -n alpha notes.txt)` — so a compaction cannot cost
a command-shaped read either. Command output itself is never recorded;
it is the model's own budget to manage.

At each requested command, choose `a` to allow, `e` to edit it, `s` to supply a
steering instruction without running it, `n` to refuse it, or `f` to allow it
and enable full access for the rest of the session. With
`--full-access`, commands run immediately, but a steer/continue prompt still
appears after every command before the next model request. Commands execute
through `/bin/sh -c` with the current process privileges. All output is shown
live, control bytes visible as `\xNN`; the agent keeps the last 64 KiB
(earlier bytes are dropped and noted in
the tool result) and returns a bounded tail to the model, so a huge `cat`
cannot blow the context window.
`/quiet` folds that live output on screen instead — a clean layout in the
plain terminal and the TUI alike: while folded, each AI-run command, task,
and job tail stays hidden and prints one marker line with the total bytes
and exit state, so command lines and exit statuses stay visible while the
bulk never scrolls past, and `/quiet` again restores the full stream. The
fold is display-only (the model's bounded tail is unchanged), `!`
commands you typed never fold, and `--quiet` starts the session folded —
also `ai tui --quiet`, whose banner line confirms the fold is on. The
marker's `/quiet` pointer is advice for an interactive reader; a one-shot
`-e` run has no prompt to type it at, so its markers carry just the bytes
and exit state.
`/force` toggles full access while the agent is running; the startup mode
remains the safer approval-based default. `/ask` toggles the model's
`ask_user` channel mid-run, unless `--no-ask` locked it off for the whole
run. `/model <name>` switches models from the next request on — the
conversation history stays, only the request header changes — and bare
`/model` names the current one. Like `-m`, it does not persist: a new run
starts from `AI_MODEL`/`DEFAULT_MODEL`.

The file tools work directly on paths instead of shell strings.
`read_file path [offset] [limit]` returns tab-numbered lines from one
workspace file (the same lines stream to your terminal, so nothing is
concealed), `list_dir path` returns sorted entries with type and size, and
both run without approval. `search_replace` edits files with whole-line
SEARCH/REPLACE hunks: the file path on its own line, then
`<<<<<<< SEARCH`, the exact existing lines, `=======`, the replacement
lines, and `>>>>>>> REPLACE` — the tool keeps `apply_patch` as an
alias for it, so sessions recorded before the rename resume and replay
their old patch calls unchanged. Each SEARCH block must match exactly one
location (add surrounding lines to disambiguate), an empty SEARCH block
creates the file, and an empty REPLACE block deletes the matched lines;
several hunks and several files fit in one call. The patch is shown before
anything runs, then the choice is `a` allow, `s` steer without applying,
`n` refuse, or `f` allow and enable full access for the rest of the session
(`--full-access` skips the prompt). Every file-tool path — reads included —
is resolved against the workspace root with symlinks followed and must stay
inside it, regardless of `--full-access`; a patch is scope-checked before
the approval prompt, so a violating patch is never half-applied. When a
later hunk fails, earlier files in the same call stay patched while the
failing file's own earlier hunks roll back, and the error reports both,
alongside guidance to re-read the file and copy the lines exactly. A
SEARCH block that matches only apart from its whitespace gets an error
that names the line and quotes it with tabs rendered as `\t`, so a
tab-versus-space slip is fixed in one retry.

The `task_state` tool maintains structured task state across rounds: a
bounded list of tasks, each with an id, a title, a status — `pending`,
`in_progress`, `done`, or `failed` — and `depends` edges naming the ids
that must be `done` first. Two argument forms cover the two moments of a
task: `{"replace": [...]}` swaps in the whole list when the plan itself
changes, and `{"updates": [...]}` applies incremental changes — a field
an update carries is the field it edits, an update on a fresh id with a
title adds the task, and an empty `replace` clears the state, as does
`/new`. The agent validates every change before committing it: ids,
duplicates, statuses, unknown dependencies, and dependency cycles are
each rejected with a specific error the model can act on, and a rejected
call leaves the previous state untouched. Each committed change prints
`[Task state updated]:` with the rendered list — statuses in a column,
open tasks with unfinished dependencies annotated `(blocked by: ...)`,
and a footer naming what is actionable now — and the result carries the
same list back to the model. The latest state is pinned into every later
request as the last system message, so the task thread survives context
pruning without re-reading a file, and it is recorded in the session
transcript (role `_tasks`) so `--continue`/`--resume` restore it; when a
transcript holds several records the latest wins. The tool moves only
agent-held state — it runs nothing and touches no files, so it needs no
approval. In the TUI a new task-state block replaces the previous one in
the thoughts pane, so the pane shows only the latest list; the tty still
echoes every update. Transcripts saved before the structured state carry
the retired `plan` tool's checklist (role `_plan`); those replay read-only
with their own header, and a `task_state replace` supersedes one.

The `memory` tool keeps a small durable store of project facts beside the
conversation. A memory is one Markdown file named for its kebab-case name,
with a one-line description in a front-matter header and the fact itself as
the body, and `MEMORY.md` indexes them all. Everything is validated before
a path is touched: names are at most 64 lowercase letters, digits, and
single hyphens, a description is one line of at most 512 characters, the
content is at most 8192, and the store saturates at 128 memories — though
saving over a name already held always works. A save lands through a
temporary file renamed into place, so a failure leaves the previous memory
intact, and a delete drops the file and rewrites the index. The store lives
under `$HOME/.ai/projects/` in a per-directory slot — the working path with
`/` replaced by `-` — so each project's facts stay separate, and
`read_file` may read it even though it sits outside the workspace. Every
run pins the index into the conversation as a system message, so memories
ride along through context resets and `--continue` without the model
re-reading the store, and `/memory` prints the same listing for the human.
In the TUI the `[AI memory tool]` request line joins the other tool calls
in the commands pane while the `[memory]` result line lands in the thoughts
pane.

The `ask_user` tool is the model's question channel: one specific question
in (2048 bytes at most), one answer line out, offered only when the model
is blocked on information only the human has. Every mode answers through
the same prompt — typed at the terminal's `[answer]: ` line, read from
`/dev/tty` in a piped one-shot, or typed in the TUI, where `[AI asks]`
joins the thoughts pane and your reply returns through the input pane —
and the call blocks without a timeout, because a question is worth waiting
for. An empty answer tells the model exactly that; a missing terminal or a
disabled channel returns a soft refusal in the tool result, so the run
continues on best judgment instead of hanging. Subagents never see the
tool at all (depth is one level). The channel is on by default, `/ask`
toggles it mid-session, and `--no-ask` locks it off for a whole run.

While an AI request or command is running, input is accepted as live steering.
Use one line per steering line and a blank line to queue the completed
direction. Steering typed during a request is sent before the next request;
steering typed during a command is sent with the command result before the next
request. Live steering cannot alter a request already submitted, but it can
guide the next turn. The `[live steering queued]` acknowledgment the terminal
prints for each queued direction is not shown in the TUI, whose `[You]` entry
in the thoughts pane already records the submission.

A lone `ESC` while a request or command runs is the interrupt gesture: the
running turn unwinds with a `[request interrupted]` notice and the session
stays alive at the next prompt, where `Ctrl+C` on a terminal would exit it.
The TUI forwards the byte to the agent behind its pipe, so the gesture works
the same there; at an idle or decision prompt `ESC` does nothing. Arrow and
function keys are escape sequences — their bytes arrive glued to the `ESC`,
which is how the two are told apart — and they pass through as edits, never
as the interrupt.

In the TUI and on a terminal, the interactive editor takes multiline input
with `C-J` for a newline and Enter to submit, and edits with the Emacs-style
keys `C-A`/`C-E` (line ends), `C-B`/`C-F` (char moves), `C-P`/`C-N`
(line moves), backspace/`C-D` (deletes), `C-K`/`C-W` (kill to
line end or word start), and `C-U`, which clears every line of the input.
Arrow keys and Home/End make the same moves on a terminal (in both the
`ESC [` and `ESC O` forms, so they work inside multiplexers). With piped
input (and in the TUI, which drives
`ai` through a pipe), input ends with an empty line instead. `/new`
starts a fresh conversation, while `/exit` and `/quit` leave the program.
`/file <path>` attaches a text file to the next prompt, the interactive
counterpart of `-f`, and `@ <path>` is the same shorthand `!` is for shell
commands. The queued file joins the next request with the same wrapper and
limits as a `-f` file, the queue empties after one prompt, and a missing
file is reported at the command itself instead of breaking the request.
A leading `~` expands to `$HOME`, since the typed line never passes
through a shell the way a `-f` argument does.

Shell mode runs a command on demand: submit a line starting with `!` —
`! make test` — and the rest of the line executes immediately through
`/bin/sh -c` with no approval prompt (you typed it yourself), with live
output streaming to the terminal and the usual command timeout. The command,
the bounded output tail, and the exit status then join the conversation as a
`<bash-input>`/`<bash-output>` context message, so the next request sees what
happened without an extra round-trip; the session transcript records it like
any other message. Because the human issued it directly, `-C` workspace
scoping and Landlock do not confine `!` commands. `!` alone prints a usage
hint.

Background jobs run the long parts out of band. `start_job` launches a
command through `/bin/sh -c` with no command timeout and appends its output
to a log file named after the job's process id: `~/.ai/jobs/<session>-<pid>.log`
with `-S <session>`, `/tmp/ai-jobs-$USER/<pid>.log` without one; it
passes the same approval prompt, workspace scoping, and Landlock confinement
as a regular command. `job_status` with an id reports how long the job has
run — or its exit status once reaped — with a bounded tail of its log, and
without an id it summarizes every job this session; it is read-only and needs
no approval. `stop_job` terminates a job with SIGTERM and escalates to
SIGKILL after a one-second grace period. Exited jobs are reaped between tool
rounds and before each model request, and leaving the agent stops every live
job. In the TUI the command pane border shows `jobs: N running (longest Xs)`
while any are live, counts the elapsed up on its own, and reports job exits
at the idle prompt instead of holding them for the next submit. `ai --clean`
— `ai tui --clean` does the same before the interface starts — unlinks every
stored job log in both locations and exits; only `*.log` files go, so
anything else kept there survives.

The `task` tool delegates a self-contained subtask to a fresh nested agent:
the parent re-execs its own binary as `ai -C <workspace> -exec <prompt>` with
the inherited `AI_*` environment plus `AI_SUBAGENT=1`, an empty context, and
the same 24-message window. The child's whole stdout — final answer plus its
`[usage]` line, so the delegation cost is visible — streams live to the
terminal and becomes the tool result, tail-bounded like command output, so the
parent's window keeps only the answer. On a terminal the child's own approval
prompts reach the human through `/dev/tty` (output interleaves on screen);
under the TUI no safe routing exists, so an allowed task runs the child with
`--no-shell` unless full access was granted with `f`. Depth is limited to one
level — subagents get no `task` or `ask_user` tool — and the child writes no
transcript: the tool result in the parent's session is the record. A
delegation obeys the command timeout like a foreground command, but a timeout
or crash is reported in the tool result rather than failing the parent
session.

`--no-shell` is a flag in its own right, not just the TUI fallback: it
registers no terminal or job tools and refuses
`!` shell mode, giving an analyst agent that can read, list, and
patch inside the workspace but never spawn a shell. The question channel
is untouched — ask_user stays armed — so a shell-free run can still pause
on a question unless `--no-ask` is given too.

`--no-ask` is the same kind of flag for the question channel: it removes
`ask_user` from the tool list and from the prompt, so no run can park on a
question nobody will answer. The channel is on by default — a human at the
terminal is the point — which makes `--no-ask` the fail-safe for headless
runs: piped one-shots, cron, and `ai tui --no-ask`, which forwards the flag
to its backend like `--load`. `/ask` then answers `[ask mode is locked OFF
by --no-ask for this run]` instead of toggling: the channel stays off for
the whole run.

At startup the agent reads the frontmatter of `.agents/skills/*/SKILL.md`
and adds one system message listing each skill's name and description. When
a task matches a skill, the model reads the full `SKILL.md` with a read-only
command, so skill-guided actions still pass the human approval boundary.
`/skills` lists the skills and `/skill <name>` loads one body into the
context. Skills never print at startup — the listing lives in `/skills`
and the model's system message — so a large library cannot clutter the
screen.

User-level skills live the same way under `~/.ai/skills/<name>/SKILL.md`
and apply in every project; a project skill wins when both define the
same name, and the shared 64-skill budget fills project skills first.
A missing `HOME` or an unreadable `~/.ai/skills` is silently skipped,
but skills dropped because the budget is full are not: the agent
prints `warning: N skills skipped; the budget is 64` on stderr.
The skills system message names both locations with the real home path,
and notes that user-level skills sit outside a `-C` workspace — there
the model asks the human to run `/skill <name>`, which the agent
itself reads and injects.

Lisp plugins add human-typed slash commands written in the Tiny Lisp
interpreter — the same bytecode compiler and stack VM embeds,
kept here as a self-contained copy that may grow with the agent — with
`defmacro`, the binding forms `let` and `let*`, the numeric primitives
`number-to-string` and `string-to-number`, and the string primitives
`string-length`, `substring`, `concat`, and `split`. At startup the agent
evaluates `.agents/lisp/*.l`
from the working directory, then `~/.ai/lisp/*.l` (`.lisp` and `.mel`
count too). Files load in sorted name order within budgets of 64 files
and 256 KiB each, a user-level file whose name a project plugin already
uses is skipped, and one that fails to parse or evaluate leaves a
warning without aborting startup — a broken plugin never blocks the
agent. One-shot runs skip plugin loading entirely.

`-l <file>` (or `--load <file>`) evaluates one more Lisp file at
startup: up to 8 files, in command-line order, after the auto-loaded
directories — and unlike them it runs in one-shot mode too, so an `-e`
run can still load customizations. The paths resolve inside the
workspace after `-C` changes directory, and the TUI forwards the flag to
its backend. A `--load` file is named by the human on the command line,
so it is trusted like a typed `/command`: `ai-send`, `ai-run`, and
`ai-complete` answer while it evaluates (`ai-run` still passes the
approval gate), which lets a startup file inject context ahead of the
one-shot prompt — auto-discovered plugin code keeps none of those. A
`--load` file that cannot be opened or read is a startup error (exit
status 1), while one that fails to evaluate only warns and the session
continues, like a plugin. Whenever any Lisp commands are loaded, the
startup banner's tail names them — `Lisp plugins: N command(s) loaded;
/plugins lists them.` — in the plain terminal and in the TUI, which
shows the backend banner; with none loaded the line is absent so the
default banner keeps its height.

A plugin registers a command with
`(ai-define-command "name" "description" #'handler)` — the name must be
a plain word and cannot shadow a built-in command — and `/plugins`
lists what loaded with each source file. Typing `/name argument` runs
`(handler)` with the argument text available through `(ai-args)`. The
return value is ignored by design: handlers report to two different
readers, `ai-print` for the human and `ai-send` for the model.

Handlers call host functions: `ai-read-file` and `ai-list-dir` read
inside the workspace scope, `ai-getenv` reads the environment,
`ai-print` displays text, `ai-send` records text the next request sees
tagged as Lisp output the human requested (a `/command` run or a
`--load` startup file) rather than a tool result, `ai-run` runs a shell
command through the same approval and
Landlock path as model commands, and `ai-complete` makes one buffered
request to the configured endpoint and returns the answer text. The
last three are effectful and only work inside a command handler or a
`--load` file, so auto-loaded plugin code cannot run shells, contact
the endpoint, or inject conversation text on its own. A long-running
evaluation is interruptible the same way a model request is.
`examples/notes.l` is a small plugin showing the shape, from argument
parsing to context injection.

`ai --version` reports the program version, build date, and short Git commit ID.

## License

GPL-3.0 or later — see `LICENSE`. The license covers everything under
`tools/ai/agent` and the publish build shipped as `libexec/ai/ai`,
except `cJSON.c` and `cJSON.h`, which are vendored from MIT-licensed
cJSON (Dave Gamble and contributors) and keep their own notice.

Every source, test, script, and example file carries an
`SPDX-License-Identifier: GPL-3.0-or-later` tag; the two vendored
cJSON files keep their MIT notice in place.
