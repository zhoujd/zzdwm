# Add a pin linter wired into make test

Status: done — with one maintainer close-out touch: the
marker list gained "[patch" at landing, covering the worklog's 16
message pins per the brief's own growth rule (the list grows when the
C adds a label family; run 3 landed one the day before). Retired:
the script and its make-test hook were removed — TODO briefs now
cite file + symbol, never file:line (the AGENTS.md rule), so anchor
liveness lost its subject and message-pin freshness returns to the
suite and review. The body below is the as-written
record of what shipped and ran for the week it lived.

Goal:

- Two drift classes cost real time this month and both are caught only
  by hand or by the slow suite:
  - Brief anchors go stale. TODO/*.md cite `file.c` against a tree
    that keeps moving; the pre-flight skill step — "verify its evidence
    against the source before assigning; a brief built on stale line
    numbers wastes the run" — is maintainer discipline, not machinery.
  - Message pins lag C edits. add-lisp-tools.md extended the
    unsupported-tool list (dispatch.c) and the test pin followed only
    when the 25-minute suite went red. The C side writes the message as
    adjacent string literals the compiler joins; the pin at
    test_session.py is the same text after the same join — the
    equivalence is mechanical, so the check can be too.
- `test/lint_pins.py`, pure stdlib, fast (no binary, no fixtures), run
  by `make test` ahead of test_agent.py — red in seconds, not after a
  suite.

Check 1 — anchor liveness (zero false positives, hard fail):

- Scan TODO/*.md for citations — a file path with a single line
  number or a line range appended; resolve each against the agent
  directory; fail when the file is
  missing or the line (or range end) exceeds the file's length.
- In-range is enough: an anchor past EOF is certainly stale, while a
  shifted-but-in-range anchor still names the right neighborhood. Do
  not try to verify the cited symbol — half the citations point at
  regions, not symbols, and a wrong-side heuristic erodes trust in the
  lint.

Check 2 — message-pin freshness:

- Walk test_agent.py and test_lisp.py with ast; collect the
  constant-folded string arguments of assertIn / assertNotIn /
  assertEqual (python adjacent literals fold the same way C's do).
  895 and 73 call sites today — the walk is cheap, the filter is not:
- Only literals carrying an agent-message marker are checked — the
  `Error: ` family and the bracketed output labels (`[AI `, `[plugin`,
  `[usage`, `[trusted`, `[job`). The marker list lives in the lint and
  grows about as often as the C adds a label, which is to say rarely.
  Everything else (fixture echoes, mock text, paths) is out of scope;
  trying to pin those is the false-positive swamp.
- A marked literal passes if it matches the C string-constant corpus —
  every string constant in the .c files with C's adjacent literals
  pre-joined, both sides source-unescaped. Two match forms, both
  needed: the literal as a substring of a joined constant (the
  unsupported-tool case), and the pin against a C format string with
  %s/%d loosened to wildcards (pins of interpolated messages like
  `Error: task_state: dependency cycle through task 1`, whose skeleton
  is `Error: %s: ...` in C).
- Escape hatch: a pin that legitimately matches no constant — text the
  C assembles from more than adjacent literals, or a label the marker
  list missed — sits in an explicit allowlist block at the top of the
  lint with a one-line reason, so the check stays hard-fail and the
  exceptions stay visible.

Implementation sketch:

- One file, test/lint_pins.py: the two checks above, main() exiting
  nonzero with file:line for each finding.
- Makefile `test` target gains `python3 test/lint_pins.py` first; it
  needs no $(TARGET), so a docs-only tree still lints.
- Self-test: seed a scratch TODO file with a past-EOF anchor and a
  pin of a mutated message; assert both fail, then delete the file —
  or keep them as fixtures under test/data if the walk should not
  touch the real TODO/ during its own self-check.
