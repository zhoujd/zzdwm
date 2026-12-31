# Commands and Approvals

Command approval, the slash-command toggles, shell mode, and the model's question channel.

At each requested command, choose `a` to allow, `e` to edit it, `s` to supply a
steering instruction without running it, `n` to refuse it, `t` to trust its
first word for the session, or `f` to allow it and enable full access for the
rest of the session. With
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
No approval mode waives the commit-convention gate. Alongside the
`--no-vcs` block, every AI-run command, job, and `ai-run` call is checked
before execution: `git merge` is refused — chained commands included, with
rebase as the way to land branches — and a commit whose inline `-m`
message carries an attribution footer (`Co-Authored-By:`, a "Generated
with" line, or a robot-emoji line) is refused with a hint naming what to
strip. The gate is default-on and unwavable, even under `--full-access`;
it scans the command string only, so a `-F <file>` message file is out of
its sight and stays the operator's check. `--no-vcs` remains the broader
switch: it additionally blocks plain commits, tags, and pushes.
`/force` toggles full access while the agent is running; the startup mode
remains the safer approval-based default. `/ask` toggles the model's
`ask_user` channel mid-run, unless `--no-ask` locked it off for the whole
run. `/model <name>` switches models from the next request on — the
conversation history stays, only the request header changes — and bare
`/model` names the current one. Like `-m`, it does not persist: a new run
starts from `AI_MODEL`/`DEFAULT_MODEL`.
`/wrapup [n|off]` re-points the wrap-up grace — the runtime twin of
`AI_WRAPUP_ROUNDS`, read when the grace starts: a line at the `[You]`
prompt sets the next turn's, and one typed while a round runs executes
at the next break and re-points the turn in flight while its budget
still runs. Bare `/wrapup` reports the grace in flight
(`[wrapup: 16 rounds]`), a count re-points it (`[wrapup: 32 rounds
from the next grace]`), `off` collapses the grace to the single
toolless final request for the session,
and anything else is refused with the accepted range. Like `/model` it
does not persist: a new run starts from the setting's value. The budget
itself (`AI_TOOL_ROUNDS`) stays startup-only; [Steering and
Interruption](steering.md) holds the ladder the grace rides and the
marks per setting pair.

The state commands share `/btw`'s live reach: `/force`, `/quiet`,
`/ask`, `/model`, and `/wrapup` typed as live steering execute at the
next break between requests instead of riding to the model as steering
text, and one typed as a one-letter decision menu's answer — the
command and patch approvals, the post-command steer menu — runs on the
spot with the menu re-prompting for the decision still pending, each
path keeping its prompt-loop boundary — a bare `/force` runs, a
`/force now` stays steering at a break and is merely an invalid answer
at a menu, as it would stay a plain prompt at the
`[You]` line. A queue holding nothing but command lines leaves the next
request free of steering text, and the TUI records the command by its
notice, not a `[You]` row — `/btw` keeps its row, the question's only
display. An interrupt on the way to that break leaves
the lines steering text, and `/help` names the set that runs there.

`/status` answers "where does this run stand" at the idle prompt — the
terminal's and the TUI's alike: the workspace root a `-C` run is scoped
to, the session name when one is attached, the last commit subject, the
working tree bounded to one screen, and the live job table. The tree is
`git status --short` with the last ten entries kept — `… N more` counts
what scrolled off, and `[status] tree clean` prints when nothing is
dirty. Every part is a read-only probe and drops out quietly when it
does not apply — no `-C`, no session name, outside a repository — while
the job part always reports, even when it reports none. Jobs are read
straight from the engine rather than through a tool call, so the table
is live the moment the command runs; [Jobs](jobs.md) documents what
its lines mean. Nothing joins the conversation, and a one-shot `-e` run
has no prompt to type it at.

`/btw <question>` asks the model one side question without touching the
conversation. The text after the space is posted as its own one-off request
— the model is told no conversation history is attached, so it answers
briefly from the question alone — and neither the question nor the answer
joins the main thread: history and transcript stay exactly as they were, and
only usage is recorded. The answer prints with a `[btw]` prefix; `Esc`
cancels the request mid-flight (`[btw] cancelled`), a network failure or a
malformed reply reports a plain error and nothing else, and bare `/btw`
prints a usage hint. The command works wherever a line can be typed: at the
`[You]` prompt, as a live steering line while a request or command runs — it
executes at the next break between requests, so the answer arrives without
interrupting the run — at the `[steer]:` prompts, whose text is filtered
the same way, and as a decision menu's answer, where it runs on the spot;
the line never joins the steering the model receives. An
interrupt that stops the request or command on the way to that break takes
the break instead: the line stays steering text and the turn unwinds as it
would without the command. The
`--btw <question>` command-line flag runs the same
flow as a one-shot, with no conversation around it — see
[One-Shot Mode](one-shot.md).

`/undo` takes back what the agent just patched. Every applied
search_replace or write_file patch is journaled, and reverting one swaps
its SEARCH and REPLACE text back: bare `/undo` reverts the most recent
patch, `/undo 3` reverts three counting back (a count past the depth reverts everything
the journal holds), and `/undo list` names the stack with the entry
numbers that count refers to. A patch that created files deletes them
again; directories the patch built to place them stay behind, since undo
restores file state, not directory state. A hunk whose SEARCH no longer
matches — something edited the file since — fails that entry and names
it, while the other entries in the
same revert still land and the summary reports how many of how many. No
approval prompt stands in the way, because the journal only unwinds edits
this session itself made. Two shapes refuse whole rather than half-apply:
a patch that deleted lines anywhere (an empty REPLACE cannot be restored
by search/replace, so the entry is refused and the model is told to
resend those lines as an instruction) and one with more than 64 hunks,
past the journal's per-patch limit. The stack holds the eight most recent
patches; anything older, and anything done outside search_replace — `!`
shell edits included — is git's to undo. What reverted is withdrawn from
the patch worklog, and the model sees a HUMAN UNDID note asking it to
re-read the touched files before editing them again. One-shot `-e` runs
have no prompt loop and no `/undo`.

The `t` answer is the middle ground: it trusts that command's first word
for the rest of the session, so a later command beginning with the same
word runs without the prompt — between per-command `a` and whole-run `f`.
The list lives in memory, sixteen first words of at most 63 characters, so
nothing outlives the process; a too-long word, an already-trusted word, or
a full list gets a plain message at the prompt. The match is first-word
only, and a command containing `;`, `&`, or `||` never matches — a lone
`|` is fine — so a trusted `make` cannot vouch for a compound line. A hit
runs immediately, marked `[trusted]`, and trust skips the human, never the
sandbox: Landlock and `-C` scoping still confine the run. `/untrust` is
interactive-only — bare it clears the whole list, given a word it drops
that one — and the TUI prompt carries the same `t`.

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

`--no-agents` is the same kind of flag for the project instructions: it
skips the workspace-root AGENTS.md pin [Workspace and
Sandbox](workspace.md) describes, so the conversation starts without the
file's rules — for a workspace whose AGENTS.md speaks to other tooling, or
a run that wants the bare prompt. The file is never touched in that run,
and `ai tui --no-agents` forwards the flag to its backend like
`--no-ask`.
