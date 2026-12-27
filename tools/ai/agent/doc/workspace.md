# Workspace and Sandbox

Where the agent runs: `-C`, the extra roots, the Landlock sandbox, and
command timeouts.

Use `-C dir` or `--cwd dir` to resolve and enter a workspace before files,
skills, or commands are handled. Commands that explicitly reference absolute
paths outside that workspace — or outside every granted extra root below —
are rejected, including in full-access mode. This is scope validation, not
a sandbox: ambiguous shell constructs and indirect program actions still
require normal approval unless `--full-access` is explicitly supplied. The
startup banner prints `Workspace: <dir>` tagged `scoped` or `unrestricted`
so the mode is visible at a glance; an `Extra directories:` line under it
names every granted root with its mode, and prints only when an operator
grant joins the built-ins — a default run keeps the banner's height,
because the TUI shows only the banner's tail. Plain `ai` in a directory
stays unrestricted, and only `-C` scopes. The working directory is also announced
to the model in a system message, so relative paths resolve against a known
location.

A `AGENTS.md` at the workspace root — or at the launch directory when no
`-C` scopes the run — is read into that same startup context: pinned whole
as a system message, so the project's rules apply to every task without
the model asking for them. The read happens once per conversation start,
so `/new` re-reads the file and a resumed session reads what is on disk
now, picking up edits between runs. Instructions are content, not
configuration: a file past 32 KB is read to the cap with a note pointing
at `read_file` for the rest rather than refused, and a missing or empty
file pins nothing — a directory without the file behaves as before.
`--no-agents` (doc/commands.md) skips the pin for one run.

Extra roots are the operator's valve on that closed scope, granted two
ways: `--add-dir <dir>` on the command line (repeatable, at most eight) or
the `permissions.additionalDirectories` array in `~/.ai/settings.json`
(doc/config.md). Each grant resolves the way `-C` does — realpath against
the launch directory, before the workspace chdir, so a relative
`--add-dir ../shared-lib` names the sibling of the launch shell's
directory, not the sibling of the workspace — and an unresolvable or
non-directory grant is a startup error, not a silent drop. An operator
root is read-write at every layer, including execution inside Landlock
(ld.so maps libraries PROT_EXEC, so an extra root without exec breaks
dynamic linking from it): it is workspace-like, not scratch. Without
`-C` the grants are accepted and inert, because only `-C` scopes.

Two roots are built in, and the layers grant them differently on purpose.
For the file tools and the command filter, `/tmp` is read-write scratch —
the system prompt already directs scratch there — and `~/.ai/projects` is
read-only, the old single-directory memory exemption generalized to the
whole tree: transcripts and saved memories are readable, writes there are
refused. Landlock grants them by what its processes are: `/tmp` keeps
the no-exec scratch set (planted binaries stay unrunnable), `~/.ai` is
read-only so a re-exec'd child `ai` reads its settings at startup, and
`~/.ai/projects` is read-write scratch so a child writes its own session —
restrictions persist across fork+exec and can never be widened, so a
scoped supervisor launching supervised runs hands every child exactly
those rights forever. `~/.ai` itself stays beyond the file tools' reach:
the settings can name the endpoint and key, and are better left unread.
Refusals at any layer name every granted root with its mode — the same
list the banner prints — so the model can see what it has even after
compaction.

On kernels with Landlock (5.13+) every approved command under `-C` is
additionally confined by filesystem rules applied after fork and before
exec, so variable expansion, command substitution, and symlinks can no
longer reach outside the workspace and granted roots even though the
command string looked clean. The ruleset grants the workspace and every
operator root read-write with execution, `/tmp` scratch (no execution or
device nodes, so `mktemp` and compiler temporaries keep working),
`~/.ai` read-only and `~/.ai/projects` read-write as above, read-execute
on `/usr`, `/bin`, `/sbin`, `/lib`, `/lib64`, `/etc`, `/proc`, and
`/dev` (plus write on `/dev/null`); everything else — including the
rest of `$HOME` — is inaccessible. The banner prints `Sandbox: landlock
rules + lexical path filter` to confirm enforcement; on unsupported
kernels it degrades to the lexical filter with a one-time warning, and
`AI_LANDLOCK=0` opts out entirely. Approval of each command is still
required as usual: Landlock bounds what runs, the human still decides
whether it runs.

The lexical filter itself stays operation-blind by design — it inspects
only `/`-absolute and `..` tokens, so a `~`-prefixed token passes
unchecked and the shell expands it; under `--full-access` without
Landlock that is how `$HOME` outside the granted roots remains reachable
today. The named-root grants are the honest replacement, and whether
`~`-tokens join the check is a recorded tightening decision, not this
round's.

Use `-t <seconds>` or `--timeout <seconds>` to bound every terminal command
for one run; `0` disables the limit. It overrides
`AI_COMMAND_TIMEOUT_SECONDS` (default 600). On expiry the command's process
group receives SIGTERM, then SIGKILL after a grace second, the session
continues, and the model receives `[command timed out ...]` plus whatever
output was captured, so it can react instead of stalling the loop.
