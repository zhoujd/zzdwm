# Landing Report

Answer "did it land?" at the end of a run without scrolling.

## Problem

A supervised one-shot run (`ai --full-access -e "fix and land it"`) can
end anywhere in a long transcript: the exit status says the run finished,
not what it changed. The supervisor — human or agent — has to scroll the
log to count commits and check the tree.

## Proposal

Track the history commands the run actually executed — the commit gate
already parses every command for git commit, tag, and push; a counter plus
the last executed commit command's message subject is enough — and print
one line just before the one-shot exit summary:

    [landing] 2 commits, tag none, push none, worktree clean

"worktree clean/dirty" comes from a final read-only `git status --porcelain`
in the workspace root, skipped silently outside a repository. Failed or
refused commands never count; `--no-vcs` runs report the zero tally without
running the status probe twice if one already ran.

Design notes:

- The tally is agent-side, taken from commands that passed the approval
  boundary, so it stays honest even when the model's own summary rounds
  up.
- Interactive UI runs print the same line at the final idle prompt before
  exit, so `/exit` and C-C land on the same answer.
- Keep it one line, bounded; the transcript already holds the detail.

## Tests

One-shot tests in the python suite: a scripted run whose terminal calls
include two commits prints the tally with the right counts; a run with a
dirty tree says dirty; a non-repository workspace prints the commit count
with no tree state; `--no-vcs` prints all-zero tallies.

## Docs

A paragraph in doc/one-shot.md describing the exit line, and a mention in
doc/sessions.md if the interactive path prints it too.
