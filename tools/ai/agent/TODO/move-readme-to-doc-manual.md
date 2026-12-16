# Move the README into a doc/ manual

Status: done (2026-12-16) — landed as 696cf41, a docs-only commit,
after the code queue it was parked behind (add-auto-memory.md,
add-ask-user.md) cleared; the design settled 2026-12-13 chose the
full-split form over a single manual file and over subsectioning in
place, exactly as proposed above. Landed shape: README.md is the slim
face (identity, quick start, manual pointer, license), 20 topic pages
under doc/ carry the old Build/Run material, and doc/ai.md is the
index — the MicroEMACS www/ shape, repaying the stub's own TODO note.
Lossless move verified by diffing the pre-move README from git
against the page concatenation; only the two commands.md key-list
lines differ, the new `t` trust documentation. The open briefs' README
citations were re-aimed at the pages (add-ask-user.md at one-shot.md,
add-undo-command.md at sessions.md, roadmap.md at building.md and
memory.md). lint_pins.py green on the post-split tree: 224 anchors,
154 message pins, 2 allowlisted. No C change, no binary, no publish
chain — it landed between code briefs without overlapping a suite
run.

## Goal

- README.md is 653 lines and the bloat is structural: `## Build` holds
  111 lines, `## Run` holds 525 (README lines 119–643) with zero
  subsections — about thirty topics (one-shot, `-C`/Landlock, sessions,
  config, retries, streaming, display escaping, compaction, read
  ledger, approvals, `/quiet`, file tools, task_state, steering, ESC,
  editor keys, `!` mode, jobs, subagents, `--no-shell`, skills, Lisp
  plugins, `-l`, host functions) stacked as anonymous paragraphs. The
  file is doing two jobs at once: project face and complete user
  manual.
- The target convention already ships in this repo: MicroEMACS keeps a
  186-line root README beside a 31-line `www/index.md` that is nothing
  but a title and a flat link list, plus 29 kebab-case topic pages of
  8–385 lines each (3241 lines total). doc/ai.md:1-3 is the stub the
  maintainer started for exactly this — "# AI Manual" with a TODO note
  preferring that index shape.
- Alternatives, considered and rejected: one doc/ai.md holding all of
  Run under section headers (a ~550-line document survives, and the
  referenced pattern is pages, not sections); subsectioning README in
  place (no move, but the file stays 650+ lines and the stub stays
  unused).

## Proposal

- README.md slims to the face, target ~80–100 lines: the identity
  paragraph stays where it is (README.md:1-6), a quick start of the
  three commands that matter first (make, the plain run, the one-shot
  example), one pointer line to doc/ai.md, and the License section at
  the tail.
- doc/ai.md becomes the index in the MicroEMACS shape: the "# AI
  Manual" title stays, then one bullet per topic page.
- Nineteen topic pages under doc/, kebab-case, content moved verbatim.
  New writing: one lead line per page, cross-page pointers where prose
  used to lean on adjacency, and the index. From-ranges are current
  README lines, prose by design — see the anchor-hygiene bullets.

| page | from | carries |
|---|---|---|
| building.md | Build 10–34, 70–117 | build.sh variants, debug, test targets, publish, install |
| starting.md | 119–124, 160–162, 500–516 | interactive run, banner, `NO_COLOR`, editor keys, `/new` `/exit` `/file` `@`, `/model` |
| one-shot.md | 125–158 | `-e`, `-f`, piped context, `/dev/tty` approvals, exit codes |
| tui.md | Build 36–56 + scattered notes | panes, forwarded flags, quit pair, jobs border, `/quiet` banner |
| editor.md | Build 58–68 | the standalone editor subcommand |
| workspace.md | 164–187 | `-C` scope validation, Landlock |
| commands.md | 189–194, 404–429, 518–527 | terminal tool, `-t`, approval keys, `/quiet` `/force`, `!` mode |
| file-tools.md | 431–453 | `read_file` / `list_dir` / `apply_patch` |
| task-state.md | 455–480 | structured task state |
| jobs.md | 529–545 | `start_job` / `job_status` / `stop_job`, `--clean` |
| subagents.md | 547–565 | the `task` tool, `--no-shell` |
| sessions.md | 196–236 | `-S`, `--continue`/`--resume`, `--list`/`--prune`, `/export` |
| config.md | 238–293 | config layers, `AI_*` keys, `~/.ai/config`, `--init-config` |
| endpoint.md | 295–327, 357–363 | transport, retries, streaming, `[usage]` |
| display.md | 329–355 | output escaping, the UTF-8 mirror rule |
| compaction.md | 365–402 | folding, `/compact`, the read ledger |
| steering.md | 482–498 | live steering, the ESC interrupt |
| skills.md | 567–585 | project and user skills |
| lisp.md | 587–640 | plugins, `-l`, host functions |

- Optional twentieth page, decided at implementation: a slash-command
  reference in the MicroEMACS wall-chart spirit — one table, every
  `/command` with a one-liner and a pointer to its page, so
  `/untrust`, `/refresh`, and `/plugins` stop being scattered through
  prose. One page of cost; drop it if it duplicates the index too
  closely.
- A documentation gap the inventory found, fixed during the move: the
  trusted-commands `t` answer (run.c:895, shipped with
  add-trusted-commands.md) and `/untrust` are undocumented — the
  approval paragraph lists only a/e/s/n/f. commands.md carries the
  full key set.
- Anchor hygiene, the mechanical heart of the move:
  - Exactly one TODO citation points into the README today: the
    one-shot-paragraph citation in TODO/add-ask-user.md's
    implementation sketch (TODO/add-ask-user.md:182, README lines
    134–154). The split
    shrinks README past it, so the split owns the repair: repoint that
    citation at the doc/one-shot.md range carrying the paragraph, and
    update the sketch's "README:" wording to name the page.
  - The other open briefs' "README:" prose mentions
    (TODO/add-undo-command.md:145-146) get the same wording pass, so
    future
    implementers land content in the right file.
  - Post-split, new briefs cite doc/ pages, and anchors get more
    stable: rewriting sessions.md shifts nothing in lisp.md, where
    today any insertion inside the 525-line Run section reflows every
    later anchor in the file.
  - The from-ranges in this brief are deliberately not citations: the
    linter's contract is that red is always a real stale anchor
    (test/python/lint_pins.py:9-13), and a range the work itself deletes
    would break that contract forever after. The pre-flight evidence
    check for this brief is reading the current README against the
    table, not a machine pass.

## Residuals, deliberately left

- Ordering against the code queue is free: if ask_user lands first,
  its README paragraphs simply ride the move; if this lands first, its
  citation repair has already pointed the ask_user brief at
  one-shot.md.
- History: the pages are cut-and-paste moves, so blame across the
  boundary needs manual digging. Accepted in a suckless-style repo
  where doc shape matters more than doc history.
- No prose rewrite rides the move — verbatim or near-verbatim only,
  seam lines new. A rewrite-plus-move diff is unreviewable, and the
  split should be judged as a split.
- The TUI page assembles from Build plus scattered Run-side notes;
  some sentences gain a pointer where they relied on adjacency.
  Accepted imprecision, better than duplication.
- Nothing in the Makefile, build.sh, or the test suite references
  README.md, so no build or test change rides this — lint green is the
  whole machine gate.

## Implementation sketch

- Cut the mapped blocks into doc/<page>.md, one lead line each; write
  doc/ai.md's index; slim README.md to identity + quick start + manual
  pointer + license.
- Fix add-ask-user.md's citation and the open briefs' "README:"
  wording.
- Document the `t`/`/untrust` key set in commands.md.
- Run `python3 tools/ai/agent/test/python/lint_pins.py` — green is the gate
  (test/python/lint_pins.py:339-342 scans TODO/*.md;
  test/python/lint_pins.py:313-319 is the resolver).
- Commit as a docs-only change — "AI: " subject, no attribution; no
  build.sh, no libexec/ai/ai, none of the publish chain.

## Tests

- lint_pins.py green on the post-split tree — the one machine check,
  and a real one: every surviving citation must resolve in-range
  against the new file set.
- Lossless move, verified by diff rather than committed tests: no
  sentence of the old `## Build`/`## Run` sections is lost or
  duplicated — the old README from `git show` against the
  concatenation of the new pages, checked with a scratch script in
  /tmp (scratch stays out of the repo).
- Every index bullet and cross-page pointer resolves to a file that
  exists — a /tmp grep, not a committed test.
- No changes to test_agent.py, test_lisp.py, or any C source;
  `make -C tools/ai/agent test` is unaffected beyond its lint target.

Refer to: TODO/add-pin-lint.md for the lint contract every citation
here rides, TODO/add-ask-user.md for the one live README citation this
move must repair, and the MicroEMACS manual under `tools/MicroEMACS/www/`
for the page-per-topic shape being copied.
