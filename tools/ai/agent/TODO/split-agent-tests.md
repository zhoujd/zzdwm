# Split the agent test suite into test/python/

Status: done — the split landed 2026-12-14 with every invariant
holding: 364 agent tests across the seven feature files (agent 108,
session 42, tools 95, jobs 25, steering 29, tui 53, memory 12), lisp
36, ai 4, execpath 18; lint 173 anchors, 119 message pins, 2
allowlisted. TEST_FILES grew to all eight pin-carrying files (the pins
followed the tests; prefixing the two old entries alone would have
dropped the count to 6), resolve_target gained a test/python
candidate so bare `test_agent.py:NN` cites keep resolving, and the
self-test's scratch tree moved with TEST_FILES. Ambiguous placements:
the read-ledger record assertions landed in test_session.py
(session-replay territory), the usage/exit-summary tests in
test_agent.py, the /file usage-hint test in test_steering.py. The
supervised run split the files and had the suite green once, then
degraded through 31 compactions to an empty response and a timeout
killed its resume; the maintainer took over and finished the
touchpoints — lint_pins repaths, Makefile enumeration, citation
repaths (add-pin-lint.md's ledger pin re-anchored to
test_session.py:277), scratch-file cleanup — by hand.

## Goal

`test/test_agent.py` is 10,415 lines and 364 tests in one file, over
nine thousand of them inside a single `AgentTests` class — past the
size where a feature's tests can be found, reviewed, or cited. The
same directory also mixes C (`test_execpath.c`) with Python, the
exact clutter `tools/MicroEMACS/test/python/` exists to avoid. Split
by feature, relocate the Python under `test/python/`, and prove
nothing was lost by count equality: the same tests, green, in more
files.

## Layout

```
test/
├── test_execpath.c          C stays at test/ (unchanged)
└── python/
    ├── harness.py           not test_*-named: never auto-discovered
    ├── lint_pins.py
    ├── test_agent.py        core, keeps the name, slims
    ├── test_session.py
    ├── test_tools.py
    ├── test_jobs.py
    ├── test_steering.py
    ├── test_tui.py
    ├── test_memory.py
    ├── test_lisp.py
    └── test_ai.py
```

- `harness.py` owns everything the tests share that is not itself a
  test: `ProgressTestResult` / `ProgressTestRunner`, `Endpoint`,
  `SlowResponse`, the response builders (`tool_response`,
  `named_tool_response`, `text_response`), the pty-claim helper, and
  a new `AgentHarness(unittest.TestCase)` base class carrying the
  shared methods (`scratch_home`, `session_store`, `run_agent`,
  `run_agent_raw`, `make_workspace`, `tool_replies`,
  `run_agent_later`, `system_prompt_text`, `memory_store`, and any
  other helper more than one feature file calls). Feature classes
  subclass `AgentHarness`; cross-file imports are already
  house-legal.
- Feature clusters, assigned by test-name and content (judge edge
  cases by the feature under test, and say so in the commit-sized
  summary at the end):
  - `test_agent.py` — the request loop, prompts and system messages,
    config/flags, mode matrix, compaction, one-shot behavior.
  - `test_session.py` — `-S` store, `--continue`/`--resume`,
    `--list`, `--prune`, transcript shape.
  - `test_tools.py` — `read_file`/`list_dir`/`apply_patch`, patch
    format and atomicity, workspace confinement, tool-args recovery.
  - `test_jobs.py` — `start_job`/`job_status`/`stop_job`, command
    timeout, job logs.
  - `test_steering.py` — live steering, approvals, trusted
    commands, editor interception.
  - `test_tui.py` — the tmux-capture tests.
  - `test_memory.py` — the memory tool, injection, `/memory`,
    read_file exemption.
  - `test_lisp.py`, `test_ai.py` — move unchanged apart from their
    `test_agent` imports becoming `harness` imports.

## Touchpoints

- Makefile: `test-lint` repaths to `test/python/lint_pins.py`; the
  `test:` target enumerates the Python files under `test/python/`
  with their new paths — explicit enumeration, never discovery, so
  `test_ai.py` stays out of `make test` and inside `test-ai`, the
  split the supervisor gate relies on; `test-ai` repaths too.
- `lint_pins.py`: `AGENT_DIR` gains one `dirname` level (three from
  `test/python/lint_pins.py`); `TEST_FILES` entries gain the
  `python/` prefix; the marker list, pin matching, and self-test are
  otherwise untouched.
- Path citations updated everywhere they appear: `doc/Agent.md`'s
  pre-flight lint command, `README.md`, and TODO briefs citing
  `test/lint_pins.py` or `test/test_agent.py` (add-undo-command.md
  cites both shapes; keep line numbers where the cited content has
  not moved, re-locate them where it has — the final lint run is the
  arbiter).
- `__pycache__` under `test/python/` must stay untracked (it is
  already ignored at `test/`; verify the pattern still matches).

## Invariants — the no-loss proof

Before and after, identical counts, all green:

- 364 tests in the agent files, 36 in `test_lisp.py`, 4 in
  `test_ai.py`, 18 execpath checks.
- lint: 173 anchors, 119 message pins, 2 allowlisted.
- `make -C tools/ai/agent test` exits 0 with the OK lines read from
  the results, and `make -C tools/ai/agent test-ai` stays the
  supervisor-owned 4-test run.
- Each new file also runs standalone (`python3
  test/python/test_<feature>.py`) — a file that only passes under
  the Makefile's invocation has a hidden import-order dependency.

## Residuals, deliberately left

- No renaming of tests: the split moves tests, it does not reword
  them; any test whose cluster is genuinely ambiguous lands where
  its neighbors are, noted in the summary.
- No style pass over the moved code beyond what the move forces
  (import blocks); the suite's voice stays as-is.
- `test_ai.py` keeps its own `SearchEngine` mock rather than sharing
  one with harness — it is the search-plugin e2e's private shape.

Refer to: `tools/MicroEMACS/test/python/` for the directory
convention being mirrored, and `TODO/add-pin-lint.md`'s roadmap entry
for why the lint must keep passing through every step that moves a
cited file.
