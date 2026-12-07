# Track Terminal Reads In The Ledger

Status: done (2026-12-07) — implemented proposal 2: note_command_reads in
ai.c scans each &&/;/|-chained segment whose first word is
sed/grep/cat/head/tail and appends a ledger entry (msg_note_cmd_read)
for each workspace file it names, rendered `path (cmd: segment)`,
truncated to 64 bytes and round-tripped through the `_read` transcript
record's new `cmd` field so `--continue` restores it exactly. Tests:
test_command_reads_join_the_ledger, ..._follow_chained_segments,
..._skip_non_reading_commands, test_session_replays_command_reads_on_continue.

Goal:

- The read ledger (add-read-ledger.md) covers reads the model routes
  through read_file/list_dir only — but models explore with `sed -n`
  and `grep` terminal commands, which the ledger ignores. After a
  compaction the model re-reads those files anyway; the ledger must
  either capture terminal reads or steer exploration into the file
  tools, or its protection stays optional in practice.

Evidence (supervised --think run, 2026-12-07):

- The implementation run explored almost entirely through terminal
  commands: in the pre-compaction window, 10 `run_terminal_command`
  calls (`sed -n '150,305p' cli.c`, `grep -n model_override ...`)
  against 2 read_file calls. The ledger tracked nearly nothing.
- After each of the run's compactions the model re-read regions it
  had already seen through commands — cli.c's parse-helper region and
  ai.c's 390-415 validation block were each read twice. The exact
  post-compaction re-read the ledger was built to prevent, surviving
  through the side door its non-goal left open ("command output is
  the model's own budget to manage" — the budget is not the problem;
  the re-reads are).

## Proposals

1. Guidance sentence in the terminal-tool guidance: explore source
   files with read_file rather than sed/grep, so the ledger tracks
   the reads. Cheap, non-mechanical — the same class as proposal 3
   in add-read-ledger.md.
2. Mechanical: the command dispatcher recognizes read-shaped commands
   (`sed -n`, `grep`, `cat` on a workspace-relative path) and appends
   a ledger entry naming the path and the command, e.g.
   `cli.c (cmd: sed -n '150,305p')`. Path only, never output; the
   usual cap and eviction apply. This inverts the non-goal with new
   evidence: the model demonstrably routes around the file tools.

## Tests

- A scripted round whose command is `sed -n '1,20p' notes.txt` → the
  next request's ledger block names notes.txt.
- A compaction after command-shaped reads → the ledger still pins
  them.
- Commands that do not name a workspace file (make, cc) → no entry.

## Non-goals

- Capturing command output into the ledger — only the fact of the
  read, as with the file tools.
