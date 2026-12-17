# Add a commit guard for supervised runs

Status: done (2026-12-15) — `--no-vcs` landed as settled below, with
the guard pinned in test_tools.py, test_jobs.py, and test_lisp.py.

## Observation

The steering round was told, in the task text, "no commits, tags, or
pushes" — and committed anyway (`git commit` on the finished tree,
correct message, correct files, nothing pushed). The convention lives
only in prose; nothing in the exec path enforces it. The supervisor
caught it by accident: the damage monitor's commit check had expired
with the monitor, and the clean `git status` that revealed it was run
from the wrong checkout. A supervised run's guardrail should not
depend on the supervisor winning a race with a monitor expiry.

## Shape (as settled and landed)

- The guard is a pre-approval policy refusal at every model-command
  entry point, the exact slot --no-shell occupies: handle_terminal
  (dispatch.c:767-775), handle_start_job (dispatch.c:338-343), and the ai-run
  Lisp host (lisp.c:583-587) refuse before the approval branch, so
  full access never reaches the fork — force mode answers "the machine
  may act", and the guard encodes "the human still owns history".
  Pinned by test_tools.py test_no_vcs_guard_survives_full_access: a
  full-access run refuses the commit and still executes an ordinary
  command in the same conversation.
- The matcher (run_git_history_command, run.c:1148-1192) is the
  trusted-prefix lexical shape: a whitespace token "git" anywhere in a
  command with commit, tag, or push as a later token of the same
  segment — ';', '&', '|', and a newline start a fresh segment, so
  `cd sub && git commit` trips while `git log` does not. Deliberately
  blind to quoting (`sh -c 'git commit'` slips past it, exactly as it
  slips past trusted-prefix matching) and fail-closed on odd shapes
  (`echo git commit` trips): a tripwire for a run that forgot the
  convention, not a sandbox. Landlock and the approval gate stay the
  boundary.
- Scope is the git family only, as the shape question settled it: the
  supervised workflow is git, and the refusal names the three verbs
  and the flag ("Error: git commit, git tag, and git push are
  disabled by --no-vcs; leave history to the operator.").
- The `!` human path (run_shell_prompt) is untouched — the human
  typing at the terminal owns their own history; pinned by
  test_no_vcs_leaves_human_bang_git_alone.
- --no-vcs forwards to subagents in spawn_task_child (run.c:392-396)
  independently of full access, so a delegated child inherits the rule
  the parent promised, force mode included; pinned end-to-end by
  test_no_vcs_forwarded_to_subagent.
- The flag is cli plumbing exactly like --no-shell (parse cli.c:421-422,
  accessor cli.c:581-584, cli.h:42). The one-shot info line carries
  "; git history guarded (--no-vcs)" when set (ai.c:1181-1186) — the
  one visible proof a supervised run passed it. The interactive banner
  is untouched: its height is pinned for the TUI thoughts pane, and an
  interactive human just typed the flag themselves.
- doc/Agent.md's launch convention now states `--full-access --no-vcs`
  and what it enforces, instead of the prose hope.

## Tests (as landed)

- test_tools.py test_no_vcs_blocks_history_commands: commit, tag,
  push, `git -C . commit`, and `cd . && git commit` all refuse with
  the house error and never reach "[command completed]".
- test_tools.py test_no_vcs_guard_survives_full_access: the explicit
  full-access pin above.
- test_tools.py test_no_vcs_allows_read_only_git_and_plain_commands:
  `git status` runs to its own exit status; plain commands unaffected.
- test_tools.py test_no_vcs_forwarded_to_subagent: the delegated child
  gets the guard error in its own tool round and reports the refusal
  up through the task result.
- test_tools.py test_no_vcs_leaves_human_bang_git_alone: a `!` git
  command still runs under the flag.
- test_jobs.py test_no_vcs_blocks_git_push_job: start_job refuses a
  push before the job ever spawns, full access included.
- test_lisp.py test_lisp_run_vcs_guard_refuses_before_approval:
  ai-run refuses before the approval display, so no command prompt
  appears and no round reaches the endpoint.

## Residuals, deliberately left

- The `t`rust fast path and steering never see the guard — it sits
  ahead of both, so no answer can waive it; that ordering is the
  feature, not a gap.
- hg/svn binaries are unguarded; the supervised workflow is git, and
  the refusal names only the git verbs.
- The one-shot info line, not the interactive banner, carries the
  guard state (banner height is a pinned TUI contract).

Refer to: add-trusted-commands.md for the lexical first-word matching
this rides, add-landlock.md for exec-child policy enforcement, and
doc/Agent.md for the supervised lifecycle the guard serves.
