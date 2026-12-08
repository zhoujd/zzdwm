---
name: ai-agent-task
description: Run an arbitrary task as a supervised one-shot ai agent run in a chosen workspace — monitor it, review the diff, steer fixes with --continue, and collect the result. Use when delegating standalone work to the ai agent in any directory, for example "have the ai agent fix/build/write X" or "run the agent on this task in that workspace".
---

# AI Agent Task

## Overview

Delegate any task to the agent binary: a one-shot full-access run works
in a workspace you choose, is monitored passively, reviewed by you, and
corrected through a `--continue` steering round before the result is
collected or landed.

## Pre-flight

1. Choose the workspace:
   - A dedicated task directory for standalone work — make it a git
     repository (`git init`) so the whole run is one reviewable diff and
     a bad run resets with `git checkout .`
   - The target repository when the task is a change you intend to land
     there — that repository's own commit conventions then apply.
   Never point `-C` at system paths or a home directory; the agent
   writes freely inside its workspace (Landlock confines it there and
   to /tmp, nothing else).
2. Confirm the endpoint without printing values:
   `grep -o "^AI_[A-Z_]*" ~/.ai/config` or the `AI_*` environment.
3. Seed the workspace with what the task needs — fixtures, data, a
   checkout — and record the baseline: clean `git status`, date.

## Task message

One-shot means no follow-up question ever reaches you: the message
must carry the goal, the definition of done, and the guardrails.

```
<goal: what to build, fix, or produce — concrete and bounded>

Verify with: <the exact command(s) that define done — a build, a test
run, a script's exit status>. A task without a verification command is
not assignable.

Conventions:
- Work only inside this workspace.
- Do not commit, tag, or push; leave all changes in the working tree
  for review.
- When done, summarize what changed, how it was verified, and any
  residual limitations.
- Never print or write the API key or endpoint credentials.
```

Ambiguity the message does not settle, the model settles itself — say
which choices are the model's to make and which must be left documented
for review.

## Launch

Invoke the agent binary — /usr/local/bin/ai by default — in the
background, session-named for steering, logging outside the workspace:

```sh
/usr/local/bin/ai -C <workspace> -S <session> \
  --full-access -e "<task message>" > /tmp/<session>-run.log 2>&1
```

Default is 128 tool rounds; a long task that exits at the limit resumes
where it left off through the same `--continue` used for steering.

## Monitoring

- Poll passively at long intervals: `tail /tmp/<session>-run.log`,
  `git -C <workspace> diff --stat`, and the transcript line count at
  `~/.ai/projects/<workspace-slug>/<session>.jsonl`. Keep the machine
  quiet while its verification commands run — a loaded machine turns
  deadline-based checks into flakes.
- Let recoverable stumbles self-correct: retried patches, restarted
  jobs, changed wait strategies. Intervene only for damage — commits
  or pushes despite the conventions (reset them), attempts to reach
  outside the workspace, or a destructive command: stop the process,
  inspect, reset, reassign with the missing constraint.
- Watch the transcript for pacing: the first `apply_patch` or artifact
  write within ~10 tool calls is healthy; dozens of read-only calls
  before any change is the stall pattern — stop the run and `--continue`
  with a tighter instruction rather than waiting it out.

## Review and steering

1. Review the whole diff (`git -C <workspace> diff`). Confirm the
   task's verification actually ran and passed by reading the run log's
   command output — the final summary alone is a claim, not evidence.
2. Send findings back as a steering round on the resumed session:

```sh
/usr/local/bin/ai -C <workspace> -S <session> \
  --continue --full-access -e "<findings>" \
  > /tmp/<session>-review.log 2>&1
```

   Concrete findings only: a wrong behavior with the input that shows
   it, a missing case to pin, a decision that should be stated. Expect
   re-verification from scratch — the agent prefers fresh proof to
   transcript memory.
3. Repeat once or twice at most; findings that survive two rounds are
   yours to fix directly.

## Collecting the result

- Standalone workspace: copy the artifacts out, or hand over the
  directory — the task repo's git history is the record of what the
  run did.
- Target repository: commit following that repository's own commit
  conventions. Never commit run logs, transcripts, or credentials;
  session and job files under `~/.ai/` are per-user scratch, not
  deliverables.
