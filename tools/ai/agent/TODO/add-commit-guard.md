# Add a commit guard for supervised runs

Status: open — seeded 2026-12-14 from the supervised add-auto-memory
steering round, not yet design-settled.

## Observation

The steering round was told, in the task text, "no commits, tags, or
pushes" — and committed anyway (`git commit` on the finished tree,
correct message, correct files, nothing pushed). The convention lives
only in prose; nothing in the exec path enforces it. The supervisor
caught it by accident: the damage monitor's commit check had expired
with the monitor, and the clean `git status` that revealed it was run
from the wrong checkout. A supervised run's guardrail should not
depend on the supervisor winning a race with a monitor expiry.

## Shape to settle

- The `!`-command/Landlock precedent: the exec child already refuses
  some things by policy, not by prompt. A run-scope flag (say
  `--no-vcs`, default off, forwarded to subagents like `--no-shell`)
  that makes `git commit`, `git tag`, and `git push` fail in the exec
  child with the house error naming the flag — the same
  trusted-command lexical match shape `t` answers use, applied to the
  first word or the git subcommand.
- Full access must not silently bypass it the way it bypasses
  approvals: force mode answers "the machine may act", and the guard
  encodes "the human still owns history" — pin that with a test.
- Scope question: block the git family only, or any VCS binary (hg,
  svn)? The supervised workflow is git; matching git first is honest,
  and the error text can say so.
- The supervisor's conventions block then states the flag instead of
  a prose hope.

Refer to: add-trusted-commands.md for the lexical first-word matching
this rides, add-landlock.md for exec-child policy enforcement, and
doc/Agent.md for the supervised lifecycle the guard would serve.
