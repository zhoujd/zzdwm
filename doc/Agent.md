# Agent

## Prompt for Agent (Claude Code, Codex) With Explicit Review & Steering Loop

Use the ai-agent-assign skill to arrange and supervise these tasks sequentially, one at a time:

1. tools/ai/agent/TODO/task-1.md
2. tools/ai/agent/TODO/task-2.md
3. tools/ai/agent/TODO/task-3.md

Rules:

• Execute the full ai-agent-assign lifecycle for each brief before starting the next (one suite at a time; never overlap builds or tests):

1. Pre-flight & Launch: verify the brief's anchors first (python3 tools/ai/agent/test/python/lint_pins.py — stale TODO file.c:123 anchors waste the run). A brief whose implementation sketch spans ~7+ files or 4+ test groups is assigned in phases along the sketch's own layers (types/parser, then wiring, then docs+tests+suite) — one fresh session per phase, the tree carrying state between phases, the supervisor gating between them — because the fold-thrash that stalls big single runs is scope-driven, not budget-driven (the ask-user run, 2026-12-15: 168 rounds landed only the self-contained half before the handoff), and narrowing each assignment attacks the root cause that raising AI_TOOL_ROUNDS cannot. Then --full-access --no-vcs -e ... with < /dev/null, and --no-ask — a backgrounded run cannot answer a question and ask_user has no timeout by design; questions belong to foreground supervised runs. --no-vcs is the enforced form of "no commits, tags, or pushes" (git commit, git tag, and git push fail in the run, full access included, forwarded to subagents): the run finishes the tree, the operator owns history.
2. Monitor passively until completion.
3. Review & Steer (Mandatory): Run ./tools/ai/agent/build.sh -p, make -C tools/ai/agent test-ai, and python3 tools/ai/agent/test/python/lint_pins.py — the supervisor owns what the agent's make test does not cover: the search-plugin e2e suite, and the anchor lint on the final tree (Status and roadmap edits land after the agent's own suite ran; test_lisp.py is the agent's, evidenced by the job-log OK line, not duplicated here). Read that OK line in the job logs under ~/.ai/jobs/ (not the exit code alone), and review the full git diff. If there are any bugs, missing edge cases, undocumented design decisions, or static size/flag regressions, resume the same session (-S <session> --continue --full-access -e "<findings>") so ai fixes its own work, then re-gate the same way before landing — the steering round's own post-steer suite evidence, never the original run's.
4. Land & Publish: Update roadmap.md, re-run lint_pins.py (the Done-paragraph edit is the last anchor change), commit sources (AI: ..., no attribution), rebuild build.sh -p, copy to libexec/ai/ai, verify static/stack/relro and --version, commit Update libexec/ai/ai, git diff --check, and push before starting the next brief.

• While monitoring transcripts and reviewing diffs, record any pacing bottlenecks, tool gaps, or UX/architecture improvements for ai as new briefs under tools/ai/agent/TODO/ in the house verb-first naming (add-<slug>.md, enable-<slug>.md, harden-<slug>.md, ...) without mixing them into the active briefs.

• Give me a concise status update after each landed brief (and whenever I ask for status) covering: landed tasks, review/steering rounds taken, published binary size/gate status, and any new TODO briefs created.
