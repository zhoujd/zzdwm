# Status Command

One keystroke of state for the human at the idle prompt.

## Problem

The idle prompt answers "what is the model doing" but not "where do
things stand": the working tree, the last landing, the live jobs, and the
session name live in four different places (`git status`, the transcript,
the jobs pane, the header). During a steered landing the human wants all
of it at once.

## Proposal

A `/status` built-in slash command registered in `builtin_commands`
(lisp.c), which prints one screen:

- the working tree: `git status --short`, bounded (the last N lines with
  a count if longer),
- the last commit: subject line only,
- live jobs: the engine's `jobs_list` summary — the same one-line-per-job
  text the job tool prints for a listing — read directly, not through a
  tool call, so the command stands regardless of the tool surface's
  shape,
- the session name and workspace root.

All probes are read-only and run through a small popen helper in the
command's handler — the same shape the landing report's tree probe in
run.c already uses — so no new model-facing execution surface appears;
a missing git or a non-repository root degrades to printing the parts
that exist. Like the other built-ins, `/status` keeps priority over
any plugin command of the same name, and it is a command, not steering:
the model never sees the output unless the human chooses to share it.

## Tests

A pty test asserting each section renders after `/status` at an idle
prompt in a repository with a dirty tree and one live job; a degradation
test outside a repository; a test that a plugin registering "status" is
rejected or shadowed as the existing builtin-priority rule dictates.

## Docs

Add `status` to the slash-command list in doc/commands.md with the one-
line description, and mention it from doc/tui.md where the idle prompt's
commands are enumerated.
