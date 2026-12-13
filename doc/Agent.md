# Agent

## Prompt for Agent (Claude Code, Code) With Explicit Review & Steering Loop

Use the ai-agent-assign skill to arrange and supervise these tasks sequentially, one at a time:

1. tools/ai/agent/TODO/task-1.md
2. tools/ai/agent/TODO/task-2.md
3. tools/ai/agent/TODO/task-3.md

Rules:

• Execute the full ai-agent-assign lifecycle for each brief before starting the next (one suite at a time; never overlap builds or tests):

1. Pre-flight & Launch (--full-access -e ... with < /dev/null or --no-ask once added).
2. Monitor passively until completion.
3. Review & Steer (Mandatory): Run ./tools/ai/agent/build.sh -p, python3 tools/ai/agent/test/test_lisp.py, inspect job logs under ~/.ai/jobs/, and review the full git diff. If there are any bugs, missing edge cases, undocumented design decisions, or static size/flag regressions, resume the same session (-S <session> --continue --full-access -e "<findings>") so ai fixes its own work, then re-gate before landing.
4. Land & Publish: Update roadmap.md, commit sources (AI: ..., no attribution), rebuild build.sh -p, copy to libexec/ai/ai, verify static/stack/relro and --version, commit Update libexec/ai/ai, and push before starting the next brief.

• While monitoring transcripts and reviewing diffs, record any pacing bottlenecks, tool gaps, or UX/architecture improvements for ai as new proposal files under tools/ai/agent/TODO/ (e.g., proposal-<slug>.md) without mixing them into the active briefs.

• Give me a concise status update after each landed brief (and whenever I ask for status) covering: landed tasks, review/steering rounds taken, published binary size/gate status, and any new proposal-*.md files created.
