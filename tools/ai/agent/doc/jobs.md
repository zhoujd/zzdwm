# Background Jobs

Background jobs with `start_job`, `job_status`, and `stop_job`.

Background jobs run the long parts out of band. `start_job` launches a
command through `/bin/sh -c` with no command timeout and appends its output
to a log file named after the job's process id: `~/.ai/jobs/<session>-<pid>.log`
with `-S <session>`, `/tmp/ai-jobs-$USER/<pid>.log` without one; it
passes the same approval prompt, workspace scoping, and Landlock confinement
as a regular command. `job_status` with an id reports how long the job has
run — or its exit status once reaped — with a bounded tail of its log, and
without an id it summarizes every job this session; it is read-only and needs
no approval. `stop_job` terminates a job with SIGTERM and escalates to
SIGKILL after a one-second grace period. Exited jobs are reaped between tool
rounds and before each model request, and leaving the agent stops every live
job. In the TUI the command pane border shows `jobs: N running (longest Xs)`
while any are live, counts the elapsed up on its own, and reports job exits
at the idle prompt instead of holding them for the next submit. `ai --clean`
— `ai tui --clean` does the same before the interface starts — unlinks every
stored job log in both locations and exits; only `*.log` files go, so
anything else kept there survives.
