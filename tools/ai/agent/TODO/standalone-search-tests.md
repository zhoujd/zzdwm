# Standalone Search Tests (`test_search.py`)

## Problem
The `ai grep` and `ai find` subcommands (with their `ai-grep` / `ai-find`
multicall names) are covered by the `SearchCliTests` class inside
`test_tools.py` — eight subprocess-driven tests sharing one scratch
workspace. The engines they ride are the agent's largest pure-logic tool
sources (`find.c` and `grep.c`: the sorted in-process walk, the
.gitignore approximation, the glob matcher, the external rg handoff),
and the same machinery carries the model-facing `grep` and `find_files`
tools. The CLI flag surface is pinned well — exit codes, options, usage
errors, engine switch, settings file — but `test_tools.py` is the
suite's largest module and mixes endpoint-scripted dispatch tests with
plain subprocess CLI tests, while several engine behaviors documented
in `doc/find.md` and `doc/grep.md` have no test found at any layer.

## Goal
1. Move `SearchCliTests` out of `test_tools.py` into a new
   `test_search.py`, tests unchanged, so the standalone CLI surface has
   its own module.
2. Close the engine gaps below so the shared machinery is pinned at the
   layer that documents it.

## Design: one module, not a pair
The motivating question named `test_find.py` and `test_grep.py`, but one
module for the pair is the better shape. The two sources share the walk
state, the ignore chain, the glob matcher, and the external-engine spawn
(`WalkState`, `ignore_matches`, `glob_matches`, `run_search_program`),
and the existing class already exercises both commands together — the
multicall test, the engine switch, the brace grammar. Two files would
force every shared-machinery test to pick a side. The name follows the
vocabulary the code already uses: `SearchCliTests`, `run_search`,
`AI_SEARCH_ENGINE`.

## Missing coverage
From the documented behavior, no test found for:

- **The three walk budgets:** the 20000-entry walk budget, the 48-level
  depth cap, and the 64 KB output cap with its truncation note asking
  for a narrower path or glob (the note lands on stderr at the CLI).
- **Context asymmetry:** a neighbor line over the 4 KB limit is skipped
  as context while match rows keep the full 64 KB line limit.
- **Glob grammar beyond braces:** bracket classes and their negation
  (`[a-c]`, `[!x]`) and escapes inside brackets; a slash-bearing glob's
  anchoring is pinned at the tool layer but not at the CLI.
- **Symlink exclusion:** hidden entries are asserted out of the walk,
  symlinks are not.
- **External-engine paths under `AI_SEARCH_ENGINE=external`:** a pattern
  rg rejects falls back to the POSIX walker; a context grep rides the
  built-in walker outright (rg's `-C` stream would count neighbors as
  matches and lie in the tallies); the glob never reaches rg's command
  line (rg ranks a whitelisting `--glob` above .gitignore) and filters
  the captured rows instead; the second `rg --files` pass feeds the
  searched tally.

## Requirements
- First audit which of the gap list is already pinned at the tool layer
  (`test_tools.py` covers gitignore negation, nesting, anchoring, and
  directory pruning there); add only what is missing, at the CLI layer.
- Keep the `run_search` helper's scratch-HOME isolation: the ambient
  `AI_SEARCH_ENGINE` drops out, and the settings-file tests pin their
  own `HOME`.
- The exit contract stays grep's: 0 a match, 1 none, 2 an error.
- The model-tool-layer `grep` / `find_files` tests stay in
  `test_tools.py` — they pin dispatch and the conversation loop, not
  the CLI.
- `make test` gains the `test_search.py` line and the suite baseline
  count moves with it; run the module solo for the new tests, then the
  full suite before landing.
- Delete this brief in the landing commit.
