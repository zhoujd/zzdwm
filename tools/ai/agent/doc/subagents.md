# Subagents

The `task` tool and its one-level nested agents.

The `task` tool delegates a self-contained subtask to a fresh nested agent:
the parent re-execs its own binary as `ai -C <workspace> -exec <prompt>` with
the inherited `AI_*` environment plus `AI_SUBAGENT=1`, an empty context, and
the same 24-message window. The child's whole stdout — final answer plus its
`[usage]` line, so the delegation cost is visible — streams live to the
terminal and becomes the tool result, tail-bounded like command output, so the
parent's window keeps only the answer. The child's last line is a
parting report, `[subagent] landed N edit(s)`: the parent's task drain
reads it and adds the child's landed edits to its own patch count, so
the working indicators and the zero-edit ladder count a delegation's
edits the moment the slot settles. A child killed by the timeout or a
crash prints no report and counts as zero. On a terminal the child's own approval
prompts reach the human through `/dev/tty` (output interleaves on screen);
under the TUI no safe routing exists, so an allowed task runs the child with
`--no-shell` unless full access was granted with `f`. Depth is limited to one
level — subagents get no `task` or `ask_user` tool. When the parent run is
recording a session, the parent reserves a transcript for the child in the
workspace's store — `~/.ai/projects/<slug>/tasks/<stem>.t<N>.jsonl`, beside
the parent's own transcript — and hands it over as the child's `--resume`
target, so a delegation's full run stays findable later; the bounded tool
result carries the path as a pointer. Without a session the child writes no
transcript, and the tool result in the parent's session is the record. Either
way the workspace itself is never written to. A
delegation obeys the command timeout like a foreground command, but a timeout
or crash is reported in the tool result rather than failing the parent
session.
