# Roadmap

Proposals for the next features. Grounded in the current set: tools =
`terminal` + `read_file`/`list_dir`/`apply_patch` + `task_state` +
`start_job`/`job_status`/`stop_job` + `task` + `memory`; flags `-C`,
`--full-access`,
`--no-shell`, `--ui`, `-f` (up to 8), `-m`, `-e`, `-t`, `--think`; skills support;
sessions with `-S` (ephemeral default, transcripts under
`~/.ai/projects/<workspace-slug>/`), `--continue`/`--resume`, and
`--list`/`--prune`; MAX_MESSAGES 24 with automatic
compaction; default 128 rounds.

## Tier 1 — high value, small diffs

Done: harden-tui-exec-path.md (a /proc/self/exe readlink that fills
the buffer is a clean refusal — the TUI reports that it cannot locate
the ai executable — rather than a two-byte overflow or a misresolved
exec path, with no PATH fallback so the sibling resolution keeps the
TUI and its backend in lockstep; the resolver lives in execpath.c and
test/test_execpath.c owns its boundary matrix);
add-named-sessions.md (`-S, --session <name>` writes
`~/.ai/projects/<slug>/<name>.jsonl`; the default is ephemeral — no
transcript and nothing written without `-S`; `--continue` resumes the
newest store transcript or the named one; `--resume` unchanged);
add-hostname-endpoints.md (getaddrinfo for `AI_API_URL` hostnames
plus `fdatasync` on session appends); add-workspace-banner.md (banner
line + working-directory system message);
add-command-timeout.md (`-t` override, 64 KiB tail-truncated capture);
add-http-retry.md (5 attempts, backoff, `Retry-After`);
add-usage-stats.md (`[usage]` line, cumulative tokens + rounds + context);
add-session-resume.md (`.ai/session.jsonl` transcript, `--continue` /
`--resume`, plan restore, torn-line tolerance);
add-file-tools.md (read_file / list_dir / apply_patch in tool.c, workspace
confinement with symlink resolution, approval prompt for patches);
add-sse-streaming.md (`"stream":true` + `text/event-stream` handling in
receive_stream, deltas reassembled into the buffered response shape,
`AI_STREAM=0` opt-out, main-thread-only output);
add-landlock.md (landlock.c direct-syscall ruleset in the exec child:
workspace rw, /tmp scratch, system trees ro, `AI_LANDLOCK=0` opt-out,
graceful degradation to the lexical filter);
add-global-config.md (`~/.ai/config` KEY=VALUE lines with the exact
`AI_*` keys, environment beats file and flags beat both, unknown key
or malformed line is a startup error, `--init-config` writes a
commented 600 template inside a 700 `~/.ai`);
add-global-skills.md (`~/.ai/skills/<name>/SKILL.md` user-level
skills beside the project's `.agents/skills`, project wins on name
collision, skills system message names both bases with the real home
path and the -C caveat); add-markdown-export.md (`/export [file]`
walks the live `messages[]` and writes readable Markdown — `## User` /
`## Assistant` sections, one fenced block per tool call with its
result, default beside the transcript or `conversation.md`, empty
conversations say so and write nothing); add-loop-guardrails.md
(conflict-marker lint in apply_patch naming hunk, line, and marker;
prompt sentences for workspace-relative SEARCH/REPLACE form and small
build-verified patches; the job_status listing carrying the last few
log lines of each running job, read from the log file every job
already spools; a building.md suite baseline — evidence from the supervised
add-markdown-export.md run); add-trusted-commands.md (a `t` answer at
the command prompt trusts that command's first word for the rest of
the session — between per-command `a` and whole-run `f`; compound
commands never match, pipes do; `[trusted]` runs still go through
workspace validation and Landlock; `/untrust` clears one entry or the
list; under full access the list is not consulted);
reject-codex-patch-envelope.md (a grammar-aware scan of lines outside
SEARCH/REPLACE blocks — `tool_patch_codex_markers` in tool.c — rejects
the Codex envelope before the path preflight can mask it as an
unresolvable path, naming the marker line and the accepted form for
both screen and model; the preflight's path rejection now carries the
offending line too, and markers quoted inside SEARCH/REPLACE blocks
still apply as content); keep-one-shot-alive-after-command-timeout.md
(a command timeout no longer touches agent_exit_status: it is a
recoverable tool result the model answers — `start_job` is exempt from
`-t` — so a one-shot run survives a timed-out command and exits with
its real status; EXIT_TIMEOUT remains the API-timeout status);
add-think-flag.md (`--think <level>` accepts off, low, high, or max
case-insensitively and sets the `reasoning_effort` request field,
mapping `off` to `none` — the endpoint has no `off` — while anything
else exits 2 before the first request; the flag beats `AI_THINKING`
for the run, the banner shows the effective value or `auto`, and
`ai tui` forwards the argument verbatim, the backend the single
validation site; implemented by the supervised session from the
pinned brief);
add-session-listing.md (`--list` prints saved sessions newest first —
name, mtime, size, line count — and `--prune <days>` (bare `30` or
`30d`) unlinks the older ones after a `y` from the terminal or
/dev/tty; the verbs stand alone, excluding each other, `-S`,
`--continue`, and `--resume`, and dispatch from `ai tui` before any
screen or backend exists, with the workspace entered so the store
resolves under `-C`; the cleanup add-named-sessions.md deferred);
add-atomic-patched-file-saves.md (save_patched_file writes a
sibling .tmp.<pid> file, fchmods it to the original's mode, fsyncs,
and renames it over the target, unlinking the temp on every failure
path — a crash or disk-full mid-patch can no longer truncate the file
apply_patch was editing; rename needing only directory write makes a
0444 target in a writable directory patchable, an intended widening
pinned by a test, and a hard-kill .tmp leftover is the accepted
residual; implemented by a supervised one-shot session, reviewed and
steered through --continue);
move-sessions-to-home.md (`-S` transcripts move from
`<workspace>/.ai/<name>.jsonl` to
`~/.ai/projects/<slug>/<name>.jsonl`, the slug the absolute workspace
path with every '/' turned to '-' — the `~/.claude/projects`
convention, so the workspace itself is never written to; the target
binds after the workspace is entered, so `-S` may precede `-C`; the
store chain mkdirs 0700 at first append; `--list`/`--prune`/unnamed
`--continue` stay scoped to the workspace's store, so one name in two
workspaces is two sessions; HOME unset with `-S` or `--continue` is a
clean exit-2 startup error, as is a store path too long for the buffer;
no auto-migration — legacy workspace `.ai/*.jsonl` stay reachable
through `--resume` only — and renaming a workspace orphans its
sessions; `.gitignore` drops the workspace `.ai/`);
add-lisp-tools.md (Lisp plugins register model-visible tools beside
their slash commands — `(ai-define-tool "name" "description" #'fn
"param"...)` with at most 8 plain-word parameters, all string-typed
and required in the emitted schema; a registry fallback in the
name→kind chain classifies the call as TOOL_LISP, the raw arguments
JSON parks verbatim in the call (16 KiB bound) for
`(ai-tool-arg "param")`, and the handler's return value rides back as
the bounded tool result, failures as `Error: tool <name>:`; the new
model-invoked context gates the effectful hosts — ai-send and
ai-complete refused, ai-define-tool refused inside it so the model
cannot grow its own toolset mid-session, ai-run behind the same
approval prompt as the shell tool — and ai-shell-quote escapes model
text interpolated into trusted-prefix commands; plugins auto-load in
one-shot too, `--no-lisp-tools` strips the registry from the schema
and propagates to subagents, and `/plugins` lists tools);
add-lisp-let.md (the `let`/`let*` special forms — bindLet conses each
binding into a fresh child environment frame with envAdd, plain `let`
evaluating values in the enclosing environment and `let*` against the
frame built so far, so setq on a bound name writes the binding and
dies with the frame; the prelude's shadowing `let` macro, which
bypassed binding validation on the compiled path, was removed, with
`dotimes` still expanding through the real form; malformed bindings
raise naming the binding; implemented by a supervised one-shot
session);
add-lisp-number-strings.md (`string-to-number` with strtod required to
consume the whole string — "42x", "abc", and "" raise — and
`number-to-string` printing `%g` exactly as writeObject renders
numbers, both 1-1-arity primitives shared with the MicroEMACS
embedder);
add-lisp-json-bridge.md (the read/assoc/equal/nth primitives — equal
reusing the interpreter's equalObjects, nth fixing the prelude
defun's negative-index hang and returning nil past the end like
assoc's missing key — plus an ai-json host in lisp.c re-rendering
cJSON output as lisp source: objects alists, arrays lists, true t,
false/null nil; examples/search.l is jq-free on curl + read +
ai-json + assoc with a guarded nth loop and an equal-based
empty-query rejection; 36 lisp tests including the matrix pins,
e2e 4/4; implemented by a supervised one-shot session, with a
--continue steering round completing the equal/nth half the first
round dropped and re-running the never-observed gate);
add-compaction-worklog.md (a second ledger beside the read ledger:
tool_apply_patch records one entry per successfully applied patch —
the path, the hunk count, the first hunk's first replacement line —
capped at MAX_LEDGER 48 / MAX_LEDGER_BYTES 4096 with oldest-first
eviction, and every request carries the synthesized "[patches
applied this session]" block so a compacted model stops re-reading
files it just patched; the fold request carries the same text for
the summarizer, sessions log `_patch` lines that replay on resume,
five tests in test_agent.py; implemented by a supervised one-shot
session); add-task-notes.md (each task_state entry gains an optional
bounded notes string — MAX_TASK_NOTES 512, described to the model as
pointers, never file contents — parsed in both the replace and
updates paths, where an empty or whitespace-only string clears the
field, a notes-only update counts as a change, and oversize or
non-string values die in the house error style; the render shows a
6-space-indented notes: line under the task, the `_tasks` state JSON
carries notes always so resume restores them; the bounds re-sized
rather than truncated — MAX_TASK_RENDER 24K→64K, MAX_TASK_JSON
64K→256K — a 64-task worst-case list riding the pin whole, pinned by
a test that delivers the notes in update batches under the tool
argument cap; the request-side task_json buffer moved to static
storage after the musl worker thread's 128 KiB stack overflowed on
it — glibc's 8 MiB secondary stack hid the crash from the gcc suite,
so the musl subset is now part of the gate; implemented by a
supervised one-shot session, reviewed and steered through
--continue); add-tool-args-recovery.md (a streamed call whose
arguments outrun delivery no longer kills the run: the transport
marks the one call — overflow on StreamToolCall, set at both
append sites, partial text dropped, stream finished anyway —
stream_finish adds a private ,"overflow":true marker,
toolcall_parse keeps the name but returns parsed-and-rejected, and
the dispatcher answers the model with the bounded per-call error
naming the tool, the 82944 byte bound, and the smaller-patches
recovery while the round's sibling calls still execute; MAX_PATCH
trimmed 64 KiB → 36 KiB and MAX_STREAM_ARGUMENTS moved to tool.h
as 2 * MAX_PATCH + MAX_COMMAND + 1024 = 82944, the same number the
error reports, so a worst-case-escaped full patch always arrives
and the transport statics derive automatically; pinned by the
per-call recovery test and the derivation check; implemented by a
supervised one-shot session).

Shipped (2026-12-11) from the lisp-tools close-out and the
supervised-run monitoring: add-pin-lint.md (`test/lint_pins.py`, the
first prerequisite of `make test` ahead of any compile: TODO
`file.c:123` anchors must resolve in-range and message pins carrying
an agent-output marker must still match the C string constants,
seconds instead of a suite: 94 anchors, 102 message pins, two
allowlisted syntax examples — the marker list grew to cover the
worklog's `[patch` family the day it landed, per the brief's own
growth rule; implemented by a supervised one-shot session).

Shipped (2026-12-14) from the agent-implements-its-own-roadmap loop:
add-auto-memory.md (`memory.c` — a per-workspace store under
`~/.ai/projects/<slug>/memory/`, one fact per `<name>.md` with a
`description:`-only frontmatter and a `MEMORY.md` index rewritten
whole through temp+rename on every save and delete, the first save
mkdir -p'ing the store 0700; a model-driven `memory` tool in the
task_state plumbing shape — raw JSON arguments, action save or
delete — enforcing name ≤ 64 kebab-case, description one line ≤ 512,
content ≤ 8192, and 128 files as named tool errors the model can
retry, overwrite refreshing in place at the cap; the listing
injects as a pinned system message from the top of
conversation_reset — after the workspace is entered, one scan per
process — capped 4 KiB with an elision count, so one-shot, `-S`
resume, `/new`, and compaction all carry it; read_file gains a
single read-only exact-directory exemption so fact bodies come
through the normal tool while arbitrary outside paths stay
rejected; `/memory` lists read-only, the `[skill]` precedent;
subagents carry the tool — the store is workspace state, not
conversation history — pinned by a test; the `[memory` marker family
joined the lint list the day it landed (171 anchors, 119 message
pins) and the `[memory]` result line routes to the TUI thoughts
pane; memory.md documents caps, store layout, and pane routing;
implemented by a supervised one-shot session — resumed after an
endpoint timeout cut the first run mid-suite — and steered through
--continue for the pane routing, the cap tests, the pin, and the
memory.md page).

Shipped (2026-12-14) as a direct maintainer edit ahead of
add-ask-user.md: the system prompt restructured from one run-on
string into four markdown sections — Workflow, Files & Patching,
Shell/Jobs & Delegation, State/Safety & Output — one rule per
bullet so clause-level rules stop living mid-sentence, the wording
maintainer-supplied verbatim; every load-bearing rule survived the
compression and one rule gained — a failed apply_patch match
re-reads the target region with read_file instead of guessing; the
safety bullet is now mechanism-neutral ("Stop and ask before using
sudo...", prompt.c:61-63), so the planned ask_user addenda append
under tool presence and no base sentence names a tool the run does
not carry; no test pins the prompt text so the suite gate ran
unchanged, and add-ask-user.md's anchors were refreshed to the
post-restructure tree (prompt.c:57-59, 61-63, 70-77); ONE_SHOT_PROMPT
followed into the same shape — a "# One-shot mode" header and four
bullets preserving every clause of the old run-on notice.

Shipped (2026-12-14) from the agent-implements-its-own-roadmap loop:
split-agent-tests.md (the 10,415-line `test/test_agent.py` split by
feature into `test/python/` mirroring
`tools/MicroEMACS/test/python/` — a harness.py module owning the
runner, fake endpoint, response builders, and the AgentHarness base,
and seven feature files: test_agent.py 108, test_session.py 42,
test_tools.py 95, test_jobs.py 25, test_steering.py 29, test_tui.py
53, test_memory.py 12 — 364 agent tests plus test_lisp.py's 36 moved
and test_ai.py's 4, count equality holding exactly; the Makefile
enumerates each file explicitly — never discovery — so test_ai.py
stays out of `make test` and inside `test-ai`; lint_pins.py's
TEST_FILES grew to all eight pin-carrying files, the pins following
the tests, AGENT_DIR gained a dirname level, resolve_target a
test/python candidate so bare `test_agent.py:NN` cites keep
resolving, and the self-test's scratch tree moved with TEST_FILES;
the five stale TODO anchors repathed — add-pin-lint.md's ledger pin
re-anchored to test_session.py:277 — and the live lint commands in
doc/Agent.md and both ai-agent-assign skill copies repathed; the
supervised run did the split and had the suite green once, then
degraded through 31 compactions to an empty response with a timeout
killing its resume, and the maintainer finished the touchpoints by
hand; all gates green — lint 174 anchors / 119 message pins / 2
allowlisted, the full suite per-file OK, build.sh -p static with
relro and noexecstack, test-ai 4/4).

Shipped (2026-12-15) from the design settled in the brief:
harden-receive-timeout.md (a receive stall — the endpoint took the
request, then fell silent past the quiet-period deadline — is
retryable like the EPROTO empty stream at the failure classifier:
ETIMEDOUT with nothing streamed joins the retryable set, so
call_endpoint re-issues under the same 5-attempt backoff instead of
killing the run at 124; EXIT_TIMEOUT survives at budget exhaustion
and whenever content already reached the screen — the never-replay
rule outranks the new retry — connect and send timeouts stay fatal
so a dead endpoint still fails fast, and the notice says retrying,
not reconnecting, because the network never went away; pinned by
four test_agent.py tests — stall-then-answer one-shot, exhausted
ladder with the reason line after the final attempt only,
stall-after-content unreplayed, interactive recovery — plus
test_jobs.py's exit-code pin re-based from its single-accept raw
listener to five scripted stalls, SlowResponse's timed-gap event
staging the stall shape with no new harness reply type; the
split-commit paste error that had every AgentHarness method in
harness.py twice — the second copy shadowing the first — removed
while there).

Shipped (2026-12-15) from the design settled in the brief:
add-commit-guard.md (--no-vcs, a run-scope flag making git commit,
git tag, and git push fail with the house error naming the flag —
the observed failure was a --full-access supervised run committing
on prose instruction alone; the guard is a pre-approval policy
refusal at every model-command entry point, the exact slot
--no-shell occupies, so handle_terminal, handle_start_job, and the
ai-run Lisp host refuse before the approval branch and force mode
cannot slip a commit through — force answers "the machine may act",
the guard encodes "the human still owns history"; the matcher is the
trusted-prefix lexical shape — a "git" token with commit, tag, or
push later in the same ; & |-separated segment, so `cd sub && git
commit` trips while `git log` runs, blind to quoting by design
because it is a tripwire for honest forgetting, not a sandbox, with
Landlock and the approval gate unchanged as the boundary; the `!`
human path stays outside the guard, subagents inherit the flag
alongside --full-access in spawn_task_child, the one-shot info line
carries the guard state, and doc/Agent.md's launch convention states
the flag instead of the prose hope; pinned by seven tests — the verb
list with compound and -C shapes, the full-access non-bypass pin,
read-only-git-still-runs, subagent forwarding end-to-end, the human
`!` path untouched, the job tool refusing a push before spawn, and
ai-run refusing before the approval display).

Shipped (2026-12-15) from the design settled in the brief:
surface-context-exhaustion.md (EXIT_EMPTY_RESPONSE, 3 — the
split-tests run ended its 127-round, ×31-fold one-shot with
`(empty response)` and exit 0, indistinguishable from success without
the transcript tail; a one-shot whose final round has no text, no
tool calls, and nothing streamed now prints an error: line naming the
fold count — always, ×0 included, because zero folds says compaction
was not the story — and returns through the -agent_exit_status idiom
the tool-call leg already uses, so both the first-response site and
the round-loop site carry the 3; the status is only claimed when the
run was still succeeding, so an interrupted or timed-out run keeps
what it earned, interactive mode keeps `(empty response)` and the
re-prompt because a human is watching, and there is no auto-remedy —
the distinct exit IS the remedy, handing the supervisor the take-over
or resume-narrower decision on the status alone; the count rides a
new msg_compaction_count accessor over the counter the [usage]
summary already prints; pinned by five test_agent.py tests — the
first-response 3 with the error line and a --continue leg proving the
session survives, the after-tool-round 3, the non-empty exit 0, the
interactive placeholder staying, and folds-then-good-text exiting 0).

Shipped (2026-12-16) from the design settled in the brief:
add-ask-user.md (the ask_user tool: one question string in, 2048
bytes at most, one line of human answer back as the tool result —
the model's single sanctioned mid-run question channel, whose
schema description carries the maintainer discipline verbatim
(genuine architectural ambiguity or destructive trade-offs only;
clear tasks act immediately; before editing 3+ files, task_state
first) beside the failure contract: no human reachable, choose
the safest reasonable course and state the assumption; every mode
answers through steering_read_interactive_line, so the interactive
terminal, the piped one-shot's /dev/tty, and the TUI backend share
one `[answer]: ` prompt, a missing terminal is a soft tool-result
refusal the run survives — deliberately not the approval loop's -1
abort — and an empty line comes back as an explicit no-information
sentinel; subagents and --no-ask runs never see the tool, and the
schema entry, the two addenda (the general channel notice and the
one-shot reconciliation), and the /ask toggle all ride that same
gate, the toggle locked off under --no-ask; the addenda attach as
extra pinned system messages in conversation_reset, which fills the
window one round sooner — two fold tests updated to match; pinned
by thirteen new tests across test_tools.py and test_tui.py:
registration with both guidance shapes, the no-terminal refusal,
the --no-ask and subagent refusals naming the gate, the oversize
question, three real-pty round trips (an answer, an empty line, a
decline), the /ask toggling both ways, the lock under --no-ask, and
two tmux TUI legs for the input-pane round trip and the locked
flag forwarding).

Shipped (2026-12-16) from the design settled in the brief:
add-undo-command.md (a /undo command over an inverse-patch journal:
every applied search_replace patch is recorded verbatim with a typed
op list derived at record time — edit, create (an unlink on undo), and
insert, an empty-REPLACE hunk that deleted lines, whose entry refuses
whole naming the file because no search/replace can put lines back —
and reverting swaps SEARCH and REPLACE back through the ordinary apply
path, newest first, one entry per pass so a refusal never wedges the
run: bare /undo takes the most recent patch, /undo <n> counts back (a
count past the depth reverts everything the journal holds), /undo
list renders the stack; no approval gate, the run.c:803 principle —
the human typed it; the popped entries are withdrawn from the worklog
so the "[patches applied this session]" pin stays truthful, the model
is told through a HUMAN UNDID user message naming the reverted paths
and asking a re-read before further edits, and a partial revert says
how many of how many landed and points at git as the full-fidelity
undo; the stack is eight entries deep with the bound reported, the
journal rides the transcript as _undo/_undopop lines so --continue
rebuilds it — a pop record withdraws both the journal slot and its
worklog line — compaction re-logs the records beside the ledger, and
/new clears it; interactive and TUI only, the "[undo" rows routing to
the thoughts pane, one-shot runs have no /undo; landed as a supervised
split assign — the engine phase by the agent, wiring and docs/tests
by the supervisor after both later-phase runs stalled on the
compaction treadmill, two takeover bugs fixed in the process (an undo
loop that re-examined a popped slot, and a compaction relog that
rebuilt the journal reversed — bare /undo after a post-fold
--continue reverted the oldest patch — caught by writing the
compaction test with two entries) — pinned by fourteen tests: the
round trip,
reverse order with create-unlink, the empty-stack, past-depth, and
full-stack bounds, usage errors, the shell-edit refusal with sibling
reverts and the partial summary, the deletion-only refusal, journal
replay on --continue, the pop record's worklog correction, /new
clearing, the compaction re-log, and the TUI thoughts-pane capture).

Shipped (2026-12-17) as a direct maintainer edit from
add-working-round-progress.md: every working indicator now names the
round in flight — the tty heartbeat and the TUI border alike gained
`, round 3/128, wrapup 3/16` beside the elapsed seconds
(`AI is working (12s, round 3/128, wrapup 3/16)`). The round state is
three ints in the shared runtime-state module, published by the turn
loop at each request site (round k issues response k+1; a retry's
round-- republishes the same number), and one renderer in util.c
splices the segment everywhere, so tty and TUI texts are identical by
construction; the TUI is a separate process, so it parses the segment
out of the printed per-request banner — the same bargain the `[jobs] `
segment already makes, and the reparsed banner republishes the border
each round with no new cross-process state. The wrap-up pair counts
the same round against AI_WRAPUP_ROUNDS, capped at the limit, and is
omitted when the advisory is off; the compaction fold runs between
the turn's rounds and keeps the segments — the counter reads the
rounds consumed, holding until the turn's next request advances it
(a same-day revision after live use: the first landing zeroed the
state for the fold's side request, and a full window folds before
nearly every request, so the blank wait dominated a mature turn and
the round info read as lost) — pinned by the re-pinned pty
choreography, a two-round heartbeat test with an advisory-off leg, a
tmux border test counting round 2/128, two fold tests asserting the
carried segment (round 1 between single-round turns, round 11
mid-turn in a 12-round tool turn), and the doc pair
(doc/config.md format paragraph, doc/endpoint.md reconnect example).

Shipped (2026-12-17) from surface-read-truncation.md (the read
window now tells the truth about itself): tool_read_file captures
whole numbered lines only — a line that will not fit the 64 KiB
output window is skipped but still counted, the scan runs to the
file's true total, and the memcpy is gated on a needed size
computed from the snprintf return instead of clipping mid-line at
the cap; the status prints the windowed form ("[file read: f,
lines 1-N of 70000]") whenever the reply is a window — cap
truncation, a limit, or an offset — reports the overflow case
explicitly when not even line 1 fits, and keeps the plain
"%ld line%s" count for a whole file returned in one window, with
the offset clamped to >= 1 before the status math so "lines 0-..."
can never print; the ai.c read_file description gained the matching
clause (a line-range status means the file continues past the last
returned line — continue reading with offset), so the guidance
prompt.c already gives is finally answerable; pinned by two
test_tools.py tests — a 70000-line file whose reply must end on a
whole line with N under the total, and a 65534-byte single line
asserting the overflow form — with both existing status pins (the
plain 3-line reply and the lines 2-3 of 5 offset window) unchanged.

Shipped (2026-12-18) from slim-ai-core.md (ai.c 2,986 -> 1,592
lines, verbatim moves, zero behavior change): the /export writer,
the whole tool-handler family, and the request cluster now live in
export.c, dispatch.c, and request.c (each with module-private
run-config statics behind one configure call plus the live /ask
and /model mirrors — a seam the suite itself caught, the
startup-only audit had missed that /model rewrites the array
mid-session), and ai_main split in place into two startup stages,
one turn engine returning TURN_NEXT/TURN_DONE for the old
loop-level continue, and fifteen command handlers, 596 -> 179
lines. Assignment record: four of six delegated runs stalled on
the compaction treadmill with zero patches (pure extractions are
by-hand work — the pattern is now memory), the two that landed
code died before their own gates, and the supervisor took gates,
anchor re-pointing (every ai.c:NNN cite construct-verified at
each phase; lint 242 anchors), REFACTOR.md's phase records, and
this Status. Residuals left deliberately: the in-place
decomposition's glue puts ai.c 6% over the 1,500 cap and leaves
ai_main (179) and build_request (275) over the function cap — a
commands.c extraction or a build_request split is a follow-up
brief. Full suite green end to end; musl publish clean with
dispatch.o and request.o linked.

Shipped (2026-12-18) from add-compaction-treadmill-notice.md: the
compaction treadmill now announces itself rounds before it kills a
run. Detection keys on recurrence, not the fold counter — a second
automatic window loss (a fold that succeeded or a plain drop,
whichever arm paid) inside the COMPACTION_MIN_ROUNDS gap latches a
one-shot notice the request builder delivers pinned behind the
summary and ledger it names, at most once per session (msg_clear
re-arms fresh sessions); a manual /compact folds on purpose, never
passes through the arm, and never counts — pinned by test. Pinned
delivery is the review's own catch: the run first landed the notice
as a turn-loop window message, but the window is full by definition
when the latch trips, and make test never runs test_ai.py — the
supervisor's test-ai gate drove the fold worked example to a changed
outcome, the notice's message slot itself evicting a live read turn
while the second fold no longer fit the scripted session; pinned
delivery costs no window slot and the fold arithmetic is untouched.
The notice names the condition (folds freeing context the next
rounds immediately refill) and the remedies (trust the pinned
summary and read ledger, keep tool output small, read narrow
ranges), and the supervisor line [treadmill notice sent] rides the
request thread's drain so the trajectory is visible in run logs.
Recurrence-over-counts is load-bearing: drops increment no counter,
and slim-ai-p4's terminal error said ×14 while 83 window-overflow
events had occurred — the existing "compacted ×N" undercounts the
treadmill more than half the time. Assignment record: attempt 1
died of an endpoint 503 before any patch; attempt 2 landed the code
and a green full suite (2679s, test_agent 129 with both new tests)
but the treadmill ate its own bookkeeping tail — 20 folds + 92
drops ending in a one-word final response — so the supervisor took
the Status, roadmap, gates, and the delivery fix; the notice could
not rescue its own session because the running binary predates it.

## Tier 2 — bigger bets

Shipped (2026-11-23), all three, in the proposed build order:

- add-background-jobs.md (done) — `start_job` / `job_status` /
  `stop_job`: approved, landlocked commands that run while the
  conversation continues, exempt from `-t`, terminated on agent exit.
- add-context-compaction.md (done) — a summarize request pins what
  pruning would drop as a `_summary` message; automatic once per
  eleven-turn window, `/compact` on demand, restored on resume,
  falls back to plain pruning if the summarize request fails.
- add-subagents.md (done) — a `task` tool delegating to a nested `ai`
  re-exec with its own empty context (`AI_SUBAGENT=1`), depth 1, live
  streamed output tail-bounded into the tool result, `/dev/tty`
  approval routing on a terminal, `--no-shell` children under the TUI,
  no child transcripts until add-child-transcripts.md shipped them.

From the subagent sketch, both deferred follow-ups have shipped:
add-parallel-tasks.md (done) — several `task` calls in one model
response run concurrently in a fixed-width table drained at the end of
process_tool_calls, results appended in call order, the depth-1 guard
unchanged; and add-child-transcripts.md (done) — with a session active
each task child writes its own `.ai/tasks/<stem>.t<n>.jsonl` through
the external `--resume` path, the tool result gains a `Transcript:`
pointer line, and `--continue` never picks a child file; without a
session nothing changes and no store directory is created.

Considered and set aside: workspace checkpoints with `/undo` (git
already covers every repo this agent works in — the checkpoint form
stays set aside; the patch-exact /undo form shipped from
TODO/add-undo-command.md), an internal fetch tool
(web access is not a design goal of a lab-endpoint agent), and
salvaging timed-out stream fragments into the conversation (a stall
mid-reply is rare enough to just re-ask; revisit if the endpoint makes
a habit of it).

## Deliberately out of scope

Plugins, embeddings/RAG, GUI — each pulls against the static-musl,
one-binary design. (Config files were once listed here;
add-global-config.md later shipped a `~/.ai/config` reusing the exact
`AI_*` keys — same key surface, `KEY=VALUE` lines, no schema, so the
one-binary objection did not apply.)

## Sandbox status note

`-C` now layers three boundaries: the lexical path filter on command
strings, realpath-based confinement in the file tools, and Landlock
filesystem rules on every approved exec (5.13+; degrades to the lexical
filter with a warning on older kernels, `AI_LANDLOCK=0` opts out).
Still out of scope: seccomp, network restrictions, chroot, setuid.
