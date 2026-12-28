# Background Jobs

Background jobs through the `job` tool: `start`, `status`, `stop`, and `list`.

Background jobs run the long parts out of band. Action `start` launches a
command through `/bin/sh -c` with no command timeout and appends its output
to a log file named after the job's process id: `~/.ai/jobs/<session>-<pid>.log`
with `-S <session>`, `/tmp/ai-jobs-$USER/<pid>.log` without one; it
passes the same approval prompt, workspace scoping, and Landlock confinement
as a regular command. Action `status` with an id reports how long the job
has run — or its exit status once reaped — with a bounded tail of its log,
and without an id — action `list` is the explicit spelling — it summarizes
every job this session; both are read-only and need no approval. Action `stop`
terminates a job with SIGTERM and escalates to
SIGKILL after a one-second grace period. Exited jobs are reaped between tool
rounds and before each model request, and leaving the agent stops every live
job. In the TUI the command pane border shows `jobs: N running (longest Xs)`
while any are live, counts the elapsed up on its own, and reports job exits
at the idle prompt instead of holding them for the next submit. `ai --clean`
— `ai tui --clean` does the same before the interface starts — unlinks every
stored job log in both locations and exits; only `*.log` files go, so
anything else kept there survives.
