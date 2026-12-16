# Workspace and Sandbox

Where the agent runs: `-C`, the Landlock sandbox, and command timeouts.

Use `-C dir` or `--cwd dir` to resolve and enter a workspace before files,
skills, or commands are handled. Commands that explicitly reference absolute
paths outside that workspace are rejected, including in full-access mode. This
is scope validation, not a sandbox: ambiguous shell constructs and indirect
program actions still require normal approval unless `--full-access` is
explicitly supplied. The startup banner prints `Workspace: <dir>` tagged
`scoped` or `unrestricted` so the mode is visible at a glance; plain `ai` in a
directory stays unrestricted, and only `-C` scopes. The working directory is
also announced to the model in a system message, so relative paths resolve
against a known location.

On kernels with Landlock (5.13+) every approved command under `-C` is
additionally confined by filesystem rules applied after fork and before exec,
so variable expansion, command substitution, and symlinks can no longer reach
outside the workspace even though the command string looked clean. The ruleset
grants the workspace read-write, `/tmp` scratch (no execution or device nodes,
so `mktemp` and compiler temporaries keep working), read-execute on `/usr`,
`/bin`, `/sbin`, `/lib`, `/lib64`, `/etc`, `/proc`, and `/dev` (plus write on
`/dev/null`); everything else — including `$HOME` — is inaccessible. The
banner prints `Sandbox: landlock rules + lexical path filter` to confirm
enforcement; on unsupported kernels it degrades to the lexical filter with a
one-time warning, and `AI_LANDLOCK=0` opts out entirely. Approval of each
command is still required as usual: Landlock bounds what runs, the human
still decides whether it runs.

Use `-t <seconds>` or `--timeout <seconds>` to bound every terminal command
for one run; `0` disables the limit. It overrides
`AI_COMMAND_TIMEOUT_SECONDS` (default 600). On expiry the command's process
group receives SIGTERM, then SIGKILL after a grace second, the session
continues, and the model receives `[command timed out ...]` plus whatever
output was captured, so it can react instead of stalling the loop.
