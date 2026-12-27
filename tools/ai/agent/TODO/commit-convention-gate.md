# Commit Convention Gate

Refuse history-shape and attribution violations before they reach git, so
the human's approval is the only review a landing needs.

## Problem

The vcs tripwire (`run_git_history_command` in run.c) only fires under
`--no-vcs`, which blocks git commit, tag, and push entirely. Without that
flag nothing checks the shape of what lands: the model may commit with an
attribution footer (Co-Authored-By, "Generated with", a robot emoji line)
or integrate work with `git merge`, both of which violate the repository
convention the human then has to catch at review. The one-shot landing
loop pays a full round-trip for every such catch.

## Proposal

A default-on gate beside the existing one, checked at the same
interception points (the terminal tool and `start_job` in dispatch.c, the
ai-run host function in lisp.c, and any other caller of
`run_git_history_command`):

- Refuse `git merge` (and `git merge` reached through chained commands,
  which the existing tokenizer already walks). History stays linear;
  rebases remain allowed because they rewrite, not merge.
- Refuse a commit whose inline message carries an attribution footer:
  `Co-Authored-By:`, `Generated with`, or a line starting with the robot
  emoji. The message rides inside the command string for `-m`, so this is
  a substring scan over the same text the tokenizer already parses.
- `-F <file>` messages are out of scope for the scan: the gate covers
  inline messages only, and the doc says so.

The refusal error names exactly what to strip and which convention it
enforces, so the model rewrites the message and re-lands in one round.
`--no-vcs` keeps its current meaning: the total block stays a superset.
Full access does not waive the gate, mirroring the start_job comment that
a backgrounded commit is still a commit.

## Tests

Extend the python suite: a commit with a Co-Authored-By footer is refused
with the strip hint, a clean message passes, `git merge` is refused while
`git rebase` is not, chained `cd x && git merge` is caught, and `--no-vcs`
still blocks plain commits. Cover the ai-run path with a lisp test.

## Docs

Document the gate in doc/steering.md (or doc/commands.md where command
approval is described) and mention it beside `--no-vcs` in the help text.
