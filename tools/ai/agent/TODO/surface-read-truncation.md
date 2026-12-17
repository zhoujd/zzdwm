Status: done (2026-12-17) — landed as sketched: whole-line capture,
the windowed status, and the ai.c description clause, pinned by the
two new test_tools.py tests.

The read ledger pins which files the model has already seen; the
read tool still misreports how much of each file that was. A
default full read that fills the 64 KiB capture window reports only
the count of lines it returned — "[file read: msg.c, 411 lines]" —
with no sign the file continues past the last line shown, and the
line at the cap is chopped mid-line where the capture stopped. The
model believes it saw the whole file, builds SEARCH hunks from
lines it never saw, and burns a round trip on the failed patch; a
verbatim copy of the chopped final line fails the same way.

Goal:

- Every read_file reply tells the truth about its window: which
  lines came back, the file's true line total when the window cut
  it off, and never a line cut in half at the cap. One read, one
  accurate model of the file, no patch rounds spent on lines the
  tool never showed.

Evidence (patch-landing hot-path review, this session):

- tool.c tool_read_file (~lines 95-174): the loop always scans to
  EOF, so `number` knows the file's true line total — but only
  offset/limit reads print it ("lines %ld-%ld of %ld"). A default
  full read that hits the TOOL_OUTPUT_SIZE cap prints "%ld
  line%s" (the returned count), so half the truth is computed and
  thrown away.
- The cap cuts mid-line by construction: `used` is clipped to
  `sizeof (output) - 1 - captured` with no regard for the line
  boundary.
- Windowed reads already reply in the target form (an offset read
  answers "[file read: ai.c, lines 895-934 of 2984]"), so the fix
  extends an established format rather than inventing one.
- prompt.c already tells the model to "check the returned line
  range in case output truncated" and to copy SEARCH blocks
  verbatim — guidance the tool cannot honor on a cap-truncated
  read, because the reply carries no range and ends mid-line.
- ai.c's run_terminal_command description routes file reading to
  read_file ("its offset and limit cover line ranges"), which
  makes read_file's truncation reporting load-bearing for every
  patch the agent lands.

## Proposals

1. tool.c only: capture complete lines up to TOOL_OUTPUT_SIZE.
   When the next numbered line would not fit whole, stop capturing
   — the loop's `counting` flag already exists for
   scan-past-the-cap behavior — and keep scanning to count the
   total. Clamp offset to >= 1 before the status math so it can
   never print "lines 0-..." (toolcall.c already clamps the value;
   the status path should not depend on that).
2. Status: print "lines %ld-%ld of %ld" whenever the reply is a
   window — cap truncation, limit, or offset > 1 — and keep the
   plain "%ld line%s" form only when the whole file came back in
   one window. ToolResult.status is PATH_MAX + 160; both forms
   fit.
3. Overflow case: when not even the first line fits (a single line
   near MAX_TOOL_LINE), say so in the status instead of returning
   an empty body — the model needs "re-read with offset/limit",
   not silence.
4. ai.c read_file description (~line 491): one clause matching the
   new behavior — when the status shows a line range, the file
   continues past the last returned line; continue reading with
   offset. prompt.c needs no change: its "check the returned line
   range" guidance becomes true once the range is always
   reported.

## Testing

- test/python/test_tools.py, beside
  test_read_file_honors_offset (~line 773): a file larger than
  64 KiB of short lines asserts the "lines 1-N of T" status, that
  line N is returned whole, and that N < T; a single-giant-line
  file asserts the overflow status. Existing pins must stay green
  — "[file read: notes.txt, 3 lines]" and "[file read: lines.txt,
  lines 2-3 of 5]" — since untruncated full reads keep the plain
  form.
- make -C tools/ai/agent ai; python3 test/python/lint_pins.py and
  test_tools.py in the foreground; the full suite as a background
  job per SKILL.md (redirect to .testlogs/full.log, poll with
  bounded loops); git diff --check before reporting.

## Notes

- No doc pins on the status format exist (checked doc/,
  README.md, examples/); only the two test pins above.
- The ledger (msg_note_read) records the path and range before
  the reply lands, so compaction safety is unaffected.
- Implementation deferred by request: this file is the plan; land
  it when scheduled.
