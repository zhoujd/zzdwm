# Add Session Listing and Cleanup

Status: done (2026-12-07)

Goal:

- The cleanup add-named-sessions.md deferred: "Session listing and
  cleanup (`-S --list`, pruning stale files) would be its own
  proposal; not bundled here." Sessions accumulate silently today,
  and `--continue` alone just grabs the newest `.jsonl` with no way
  to see what exists.
- `ai --list` prints one line per session; `ai --prune <duration>`
  removes stale ones with the same confirmation discipline as every
  other destructive act in the agent.

Implementation sketch:

- `find_newest_session` already owns the scan idiom (opendir/readdir/
  stat, `.jsonl` suffix via `strrchr`, `S_ISREG`, strict `>` mtime).
  Factor that loop into `scan_sessions`, which fills an array of
  {name, mtime, size} and is called both by `find_newest_session`
  (behavior unchanged) and by the listing path.
- Output, sorted newest first, one line per session:
  `work      2026-12-04 11:02   412 KiB   213 lines` — the line count
  is a buffered read tally, not a parse; anything finer would mean
  walking every file's JSON for no decision it changes.
- The verbs stand alone as `--list` and `--prune`, not `-S --list`:
  `-S` without a name is a usage error today (`valid_session_name`
  rejects the empty name), so the deferred spelling cannot work.
  Both are handled in cli.c beside `parse_session_flag`, print and
  exit 0, and are mutually exclusive with `-S`, `--continue`, and
  `--resume` in any combination — they are pre-flight actions, so no
  conversation ever starts.
- `--prune` takes days (`--prune 30d`), unlinks sessions whose mtime
  is older, prints each removal, and asks `y` on /dev/tty before
  touching anything. A missing `.ai` is not an error: `[session] no
  sessions in .ai` and exit 0 for `--list`, nothing to do for
  `--prune`.
- Roughly 110 lines in session.c plus cli.c flag handling. Tests:
  create two sessions with pinned mtimes (the epoch-1 trick from
  add-named-sessions), assert the sort order and the line count in
  `--list` output; `--prune` with a threshold between the mtimes
  removes exactly the old one after `y`; every bad flag combination
  exits 2; the TUI is untouched — listing happens before any backend
  exists, and existing `--continue` tests stay green.

Open questions:

- Prune threshold format: days only — bare `30` or `30d` accepted (resolved; `Nm`/`Nh` rejected)
  durations? Days only — anything finer belongs to `rm`.
- Should `--list` also show job logs and task transcripts if
  add-child-transcripts.md lands? Proposed no — sessions only; the
  name of the feature is the contract.
