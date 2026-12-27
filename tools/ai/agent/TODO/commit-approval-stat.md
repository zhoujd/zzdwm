# Commit Approval Stat

Show what a proposed commit would land, on the approval line itself.

## Problem

When the model asks to run `git commit`, the approval prompt shows the
command but not its payload. The human either approves blind or spends a
round-trip asking for the diff — the exact friction "quick land patches"
wants gone.

## Proposal

When the terminal tool (or start_job) presents a command that the history
tripwire classifies as a commit for approval, render one summary line
above the prompt:

    staged: 4 files, +212 / -35 (git diff --cached --stat)

Implementation: a read-only `git diff --cached --stat` piped through the
same workspace-root execution path the tool already uses, reduced to the
last stat line. It must never prompt or mutate (diff is read-only), must
not run when the command is auto-approved under full access or forced
steering, and must degrade silently if git is absent or the directory is
not a repository — a missing stat never blocks or delays the approval.

The line joins the transcript like the other labeled rows, so the TUI
panes and the plain UI both show it for free.

## Tests

A pty test that stages files, submits a commit through the model's
terminal tool in steer mode, and asserts the staged summary appears with
the right counts before the approval prompt; a test that full-access runs
print no stat line; a test that a non-repository directory still reaches
the prompt without the line.

## Docs

One paragraph in doc/steering.md beside the approval prompt description.
