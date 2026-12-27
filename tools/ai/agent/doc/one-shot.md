# One-Shot Mode

Single-request runs. Approvals and the question channel they use are in [Commands and Approvals](commands.md); the working directory and sandbox in [Workspace and Sandbox](workspace.md).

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

`--btw <question>` asks the model one side question and exits — the CLI
form of the interactive `/btw` command described in [Commands and
Approvals](commands.md). The question is posted as its own one-off request,
the answer prints with a `[btw]` prefix, and neither side is recorded
anywhere: only usage is. The flag stands alone — combining it with `-e`,
`-S`, `--continue`, `--resume`, `-f`, or `--ui` is a usage error (exit
`2`), as is an empty question, while whitespace alone prints the same usage
hint as bare `/btw` and exits `1`.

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

Just before the exit summary, one line answers "did it land?" without scrolling
the transcript:

    [landing] 2 commits (last: add the gate), tag none, push none, worktree clean

The tally counts the history commands the run itself executed past the
approval boundary — commits, tags, pushes — so failed and refused commands
never count and an optimistic model summary cannot inflate it; the last
executed commit's message subject rides along when the command carried `-m`.
The tree state comes from one read-only `git status --porcelain` in the
workspace root at exit, and a workspace that is not a repository prints the
counts with no tree verdict. `--no-vcs` runs report the zero tally for the
same reason. A run stopped by the round budget prints the same line after
the stop notice — the wrap-up window can end a stalled run well before the
budget (the notice says the window closed with zero edits landed), while a
run that lands its edits runs to the budget's own window, whose final
request carries no tools so the answer arrives as text (see
[Configuration](config.md) for the ladder) — and interactive runs print it
at the final idle prompt before exit (see [Sessions](sessions.md)).
