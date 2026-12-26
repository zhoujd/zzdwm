# Agent Instructions

## Commit Conventions

- Never include any agent attribution (e.g. Claude Code, Codex) in commit messages.
- Never add "Co-Authored-By" lines or generation footers to any git metadata.
- Keep master history linear: integrate branches with `git rebase` (fast-forward
  style), never `git merge` commits.

## Workspace Instructions

- Create or update skills in `.agents/skills/<skill-name>` by default.
- Never create or edit unrequested scratch or plan files in the workspace;
  only update `tools/ai/agent/TODO/` briefs when explicitly assigned, and
  never add `file:line` anchors, file line counts, date stamps, or commit
  hashes (use file paths and symbol names instead).
- Locate symbols fresh with `rg` / `Grep` and always `Read` target lines
  immediately before editing rather than relying on remembered offsets.
- Put scratch files, test binaries, and logs in `/tmp` (never in the workspace)
  and remove temporary files before finishing.
