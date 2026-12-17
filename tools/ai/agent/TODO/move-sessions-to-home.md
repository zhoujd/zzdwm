# Move Session Transcripts Under ~/.ai

Status: done (2026-12-08)

Goal:

- All agent state lives under ~/.ai: `-S` transcripts move from
  `<workspace>/.ai/<name>.jsonl` to
  `~/.ai/projects/<workspace-slug>/<name>.jsonl` — the layout Claude
  Code uses for `~/.claude/projects/-data-zach-zzdwm/`.
- `-S` never creates or writes anything inside the workspace.

Evidence (source audit, 2026-12-08):

- session.c:278 builds `.ai/%s.jsonl` relative; it resolves under the
  -C workspace only because both entry points enter it first (ai.c
  1862-1867 realpath + chdir of the -C argument; tui.c 318-323 the
  same for `ai tui`, which the --list/--prune dispatch already relies
  on). The scan (session.c:86, 101), the append-time mkdir
  (session.c:355-356), the no-previous-session message (ai.c:1218-1219
  naming `.ai`), and both help texts (cli.c:50, tui.c:240) assume that
  location.
- ai.c:1051 resolves -C through realpath into workspace_root before
  the chdir, so the absolute workspace path is known at session-open
  time but not at cli parse time, where session_set_name records -S —
  flags parse in argv order, so -S can precede -C.
- Transcripts are the only workspace-resident agent state: job logs
  (jobs.c:422), config, skills, and lisp all live under ~/.ai already,
  and .gitignore:26-27 exists solely to hide the workspace `.ai/`.

## Proposal

- Store layout: `~/.ai/projects/<slug>/<name>.jsonl`, where slug is
  workspace_root with every '/' (the leading one included) turned into
  '-': `-C /data/zach/zzdwm -S graph-driver-so` writes
  `~/.ai/projects/-data-zach-zzdwm/graph-driver-so.jsonl`. Slugs are
  never decoded; two workspaces whose paths munge alike share a store
  — accepted.
- Build the store path after the workspace is entered (first open or
  scan), not at -S parse time.
- mkdir ~/.ai/projects and the slug directory 0700 at first append;
  today's mkdir(".ai", 0777) sat inside a workspace, the store sits
  inside the 700 ~/.ai the config module owns.
- Scope unchanged: --list, --prune, and unnamed --continue see the
  current workspace's store only, so the same -S name in two
  workspaces becomes two independent sessions.
- --resume <path> unchanged; /export's beside-the-transcript default
  moves into the store directory.
- HOME unset with -S or --continue: clean startup error, like the
  config module's HOME errors — not silent ephemerality.
- The store path joins HOME, "/.ai/projects/", the slug, and the
  name; HOME and the slug can each approach the path buffer's size,
  so the join needs an explicit fit check that fails cleanly.
- No auto-migration: existing `<workspace>/.ai/*.jsonl` stay reachable
  through --resume only; --list/--prune/--continue stop seeing them.
  Transcripts are scratch and there are three; a hand move beats
  permanent dual-path code.
- Help texts (cli.c:50, tui.c:240), the no-previous-session message
  (ai.c:1218-1219), and the comments naming `.ai/` say the store.
- Trade-off accepted: renaming or moving a project orphans its
  sessions under the old slug (Claude Code has the same property);
  --resume still reaches the files.

## Tests

- -S writes `<scratch HOME>/.ai/projects/<slug>/<name>.jsonl` and
  leaves the workspace directory listing untouched (no `.ai`
  created).
- Session tests pin HOME to the per-test scratch directory.
- --list, --prune, and unnamed --continue read the slug store; the
  same session name under two -C workspaces yields two files, each
  listed only from its own workspace.
- A HOME or slug long enough to overflow the path buffer: clean
  error, nothing written.
- HOME unset with -S: exit 2 with the message, nothing written.
- A legacy `<workspace>/.ai/foo.jsonl` is invisible to --list and
  survives --prune untouched.

## Landing notes

- .gitignore:26-27 (the `.ai/` entry) becomes dead; remove it with
  this change.
- roadmap.md's Tier-2 add-child-transcripts.md paragraph still says
  `.ai/tasks/<stem>.t<n>.jsonl`; reword it to the store.
- The ai-agent-assign skill's monitoring step points at
  `.ai/<session>.jsonl`; update it (and the user-level ai-agent-task
  skill's scratch note) to the store path.

## Review decisions (2026-12-08)

- Implemented directly, not through a supervised session.
- The store path is built by `session_bind` from ai_main after
  `enter_workspace`, once, before the banner or any verb can print or
  scan a path; `session_store` caches the directory for the process
  lifetime. The TUI needs no bind of its own: it forwards flags to the
  backend, whose ai_main does the work.
- HOME-unset exits differ by caller, matching the config module's
  split: exit 2 for `-S`/unnamed `--continue` (startup error, message
  from session_bind/find_newest_session), exit 1 for `--list`/`--prune`
  (file error). The message prints once — bind checks the name before
  it asks for the store.
- The named-without-HOME branch in job_log_path (jobs.c) is now
  unreachable — a named session cannot start without HOME — but stays
  as defensive code; its test was repurposed to pin the
  `$HOME/.ai/jobs/<name>-<pid>.log` location every named run now takes.
- Residuals accepted as proposed: no auto-migration, slug ambiguity,
  rename-orphans, pre-existing directory permissions keep theirs.
