---
name: ai-agent-assign
description: Assign a TODO brief or implementation task to the supervised ai agent in one of two modes — full assign (whole brief, one monitored run; also the mode for observing and improving agent behavior) or split assign (supervisor splits a big brief into phases first, one run each) — then monitor, review, steer through --continue, and land. Use when delegating coding work to the local ai agent or supervising a monitored agent run.
---

# AI Agent Assignment

## Overview

Delegate real implementation work to the agent binary itself in one of
two assignment modes: a full assign hands the whole brief to one
one-shot full-access run, a split assign has the supervisor cut a big
brief into phases and hand each to its own run. A maintainer review
follows either way, and a `--continue` steering round closes the review
findings before the change lands. The maintainer (this session) owns the
publish chain; the agent never commits or runs build.sh.

## Pre-flight

1. Pick the TODO brief under `tools/ai/agent/TODO/`. Verify its evidence
   against the source before assigning — a brief built on stale line
   numbers wastes the run. Leave genuine design decisions out of the
   brief: discovering them is the point of delegating.
2. Confirm the endpoint without printing values:
   `grep -o '"AI_[A-Z_]*"' ~/.ai/settings.json` or the `AI_*`
   environment. The config now lives in `~/.ai/settings.json` (same
   keys, nested under an `env` object; the legacy `~/.ai/config`
   reader is gone), and `ai --init-config` scaffolds a mode-600
   template when the file is missing.
3. Record the baseline: `git log --oneline -1`, clean `git status --short`,
   date. The final diff must contain exactly the intended files.

## Assignment modes

Pick the mode at pre-flight; both share the launch, monitoring, review,
and landing sections below.

### Full assign — one run, whole brief

The entire brief goes to one fresh session that carries it end to end.
This is the default for ordinary briefs, and it is deliberately the
mode for monitoring and improving agent behavior: an unsplit run is the
honest specimen — pacing, self-correction, compaction drift, and
pathologies all show themselves at full scale, and nothing about a
phase boundary is smoothing them away. A supervised full assign that
lands only the change wasted half the run: record what the agent did
under pressure (the pacing metrics below, self-corrections worth
keeping, drift worth a TODO brief) as improvement candidates while
watching, not after the fact.

### Split assign — supervisor splits first, then assigns each phase

For real delivery on a big brief: a sketch spanning ~7+ files or 4+
test groups is split by the supervisor before any run, along the
sketch's own layers — types/parser first, then wiring, then
docs+tests+suite — then each phase is assigned as its own fresh
session, one launch per phase, the working tree carrying state between
phases, and the supervisor gating (build + review) between them.

Why: the fold-thrash that stalls big single runs is scope-driven, not
budget-driven. The ask-user run (2026-12-15, 10-file brief) spent 168
rounds re-reading anchor regions that every compaction dropped, landing
only the self-contained half before the handoff; raising
AI_TOOL_ROUNDS buys rounds, not focus — narrowing each assignment is
what attacks the root cause. Smaller briefs stay full assign.

Each phase's task prompt names the phase's file list and the brief
section it implements, repeats the conventions block in full
(conventions do not survive compaction), and states that earlier-phase
work is already in the tree to build on, not to re-verify.

## Launch

One launch per assignment: one session for a full assign, one per phase
for a split assign (session names carry the phase, `<session>-p2`).
Run the published binary in the background, session-named for later
steering, logging outside the repository:

```sh
/data/zach/zzdwm/libexec/ai/ai -C /data/zach/zzdwm -S <session> \
  --full-access --no-vcs --no-ask -e "<task>" \
  > /tmp/<session>-run.log 2>&1
```

`--no-vcs` makes git commit, tag, and push fail in the run (the enforced
form of the no-commit convention, full access included); `--no-ask`
strips ask_user, which has no timeout by design and would hang forever
in a backgrounded run nobody answers.

The `-C` scope already grants what an assignment needs: `/tmp` is
read-write scratch (no exec under Landlock) and `~/.ai/projects`
read-only, so the no-scratch-in-repository convention is enforced by
the sandbox, not just stated in the prompt. `--add-dir <dir>` (up to
eight) grants an extra read-write root for the rare brief that needs
one.

Task prompt shape — the brief carries the design, the conventions block
carries the guardrails, and nothing mentions pacing (the system prompt
owns that):

```
Implement tools/ai/agent/TODO/<brief>.md in this repository.

Read the brief first: <one line on what it contains>.

Conventions:
- <language and style conventions matching the target files>
- Do not commit, tag, or push. Do not run build.sh. Leave all changes
  in the working tree for maintainer review.
- Build and run the full agent suite until green:
  make -C tools/ai/agent test
- When done, set the brief's Status line to done with a summary.
- Never print or write the API key or endpoint credentials.
```

## Monitoring

- Poll passively at long intervals: `tail /tmp/<session>-run.log`,
  `git diff --stat`, and the transcript line count at
  `~/.ai/projects/<workspace-slug>/<session>.jsonl`. Keep the machine
  quiet while its suite runs — no builds, no extra tmux (the TUI
  deadline tests flake under load).
- Pacing metrics from the transcript: count assistant `tool_calls` and
  find the first patch call index (`search_replace`; `apply_patch` in
  transcripts predating the rename). Healthy is the first patch within
  ~10 tool calls and small sequenced diffs; pathology is dozens of
  read-only calls before any patch. Compaction rewrites the transcript
  with pinned reads at the head — metrics are per active window.
- Do not intervene on recoverable stumbles. Observed self-corrections:
  stopping a silent suite job and re-running it timeout-wrapped,
  switching from `job_status` polling (one model round per poll) to
  sleep and ps-liveness waits, diagnosing failed SEARCH hunks with od.
  Intervene only for real damage: a git commit (reset it), build.sh, or
  scope escape. One pacing exception: zero patches by round ~30 with a
  rising fold count means the run is in verify-everything-then-patch
  pathology — steer early with a `--continue` "land the first coherent
  hunk now" instead of waiting for the budget.
- The full suite needs most of an hour (511 tests across nine
  modules, 2026-12-23; it was ~45 minutes at 455 tests on 2026-12-18
  and keeps growing); `timeout 2700` jobs no longer cover it — have
  the run use `timeout 3600` or the job kills the suite mid-run and
  looks like a failure.

## Review and steering

1. Gate the work yourself: `./tools/ai/agent/build.sh -p` (the musl
   -Werror gate catches what local gcc does not) and `make -C
   tools/ai/agent test-ai` — the supervisor owns what the
   agent's `make test` does not cover: the search-plugin e2e suite,
   `test_ai.py`'s fold worked example (`make test` never runs it, and
   on 2026-12-18 it caught a landing whose window-message delivery
   evicted a live read turn while the run's own green suite watched),
   and the Status edit that lands after the agent's own
   suite ran. Read the suite evidence
   in the job logs under `~/.ai/jobs/` — the OK line, not the exit
   code alone; test_lisp.py is the agent's, evidenced there, not
   re-run here.
2. Review the full diff. Design decisions the agent made (behavior
   widenings, accepted residuals) belong in the brief; an unstated one
   is a review finding, not necessarily a code bug.
3. Steer with a second one-shot round on the resumed session:

```sh
/data/zach/zzdwm/libexec/ai/ai -C /data/zach/zzdwm -S <session> \
  --continue --full-access -e "<review findings>" \
  > /tmp/<session>-review.log 2>&1
```

   Give concrete findings that require a decision, a documented choice,
   or a pinning test — not vague directives. Expect re-verification,
   possibly of the whole suite: resumed sessions cannot see prior job
   records, and the agent prefers fresh proof over transcript memory.
   `--btw <question>` is not a lighter steering channel: it refuses
   `-e`, `-S`, and `--continue` (usage error), asks one context-free
   question, and records nothing — the assigned session stays
   untouched, reachable only through `--continue`.

## Landing

1. Delete the landed brief file from `tools/ai/agent/TODO/` in the
   landing commit — done briefs do not stay in the tree, and there is
   no roadmap to append to (the 2026-12-18 cleanup retired both). The
   durable record is git history: the brief, last touched by the run's
   Status-done summary, stays recoverable there.
2. Commit the sources with the `AI: ` subject prefix, no attribution
   lines. Then publish following the ai-agent-test skill: rerun
   `build.sh -p` after the source commit so `version.h` stamps it,
   verify static/stack/relro and the `--version` stamp, `cp
   tools/ai/agent/ai libexec/ai/ai`, commit `Update libexec/ai/ai`,
   `git diff --check`, push.

## Guardrails

- Run logs and scratch files stay in /tmp; never write live-run output
  into repository files.
- One suite at a time; never overlap the agent's suite with your own
  builds or tests.
- The agent runs full-access and could commit or run build.sh despite
  the conventions — watch for both while monitoring and reset if it
  happens.
