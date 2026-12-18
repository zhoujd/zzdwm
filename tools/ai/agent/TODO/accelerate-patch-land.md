# Accelerate Patch Landings

Status: done — proposals 1-3 below landed; proposal 4, already marked
optional, stays unimplemented by choice. `tool_apply_patch` names each
hunk's post-patch line range in its success status (hunk 1: line 3,
hunk 2: lines 7-9 — ranges shifted to reflect every later hunk), a
SEARCH near-miss quotes the five numbered lines around it through
`render_near_snippet` in tool.c, and the Workflow prompt sentence sends
each small patch through a fast syntax check (`cc -fsyntax-only` or the
file's `.o`) before any full build. The optional read_file window clamp
is declined: a windowed reply already names the lines it returned of
the file's true total, so a too-tight read is visible and cheap to
follow up, and an implicit clamp would blur what the model actually
asked to see.

To make patches land faster and with fewer failed `search_replace`
round-trips, the highest-leverage upgrades live in **tool feedback and
C diagnostics** rather than adding more system prompt text.

### 1. Add Post-Patch Line Ranges to `tool_apply_patch` Output

Right now, `tool_apply_patch` returns:

```text
[patch applied: 2 hunks, +119 -7 lines] to tools/ai/agent/msg.c
```

Because it doesn't report where each hunk landed, the agent has to
spend an extra `read_file` call just to rediscover shifted line
numbers if it needs to edit further down in the same file.

* **Fix:** Record the post-patch `(start_line, end_line)` for each
  applied hunk in `tool_apply_patch` (e.g., `hunk 1: 120-185, hunk 2:
  410-462`).
* **Payoff:** The model immediately knows the exact new offsets of the
  rest of the file without guessing or doing an exploratory read.

### 2. Return Nearby Context Lines on `SEARCH` Mismatch

In `tool_apply_patch`, when `occurrences == 0` and
`find_line_block_relaxed` finds a near match, it currently prints only
**one line** (`the file has "%s" there`). For a 10-line `SEARCH`
block, a single-line hint often forces the agent to call `read_file`
anyway to see the surrounding lines.

* **Fix:** Include a 5–10 line `<lineno>\t...` snippet centered around
  `near_line` directly inside the error message.
* **Payoff:** Turns a 2-step recovery (`search_replace` fail ->
  `read_file` -> `search_replace`) into a 1-step recovery
  (`search_replace` fail with snippet -> `search_replace`), while still
  obeying "re-read rather than guess" because the tool gave verbatim
  lines.

### 3. Add a Single-File Syntax/Compile Check Before Full Builds

Your prompt already says `"build after each"`, which is great, but
running a full `make` after every small hunk can slow down multi-patch
edits.

* **Fix:** In `# Workflow`, encourage a fast syntax/type check on the
  touched `.c` file first (`cc -fsyntax-only -Wall -Wextra ...` or
  `make <target>.o`), saving full builds/test suites for when a
  multi-file change is complete.
* **Payoff:** Catches missing semicolons, wrong struct fields, or
  mismatched prototypes in ~50ms right after `search_replace`.

### 4. Auto-Expand Surrounding Context in `read_file` (Optional)

Agents frequently call `read_file` with a tight window (e.g.,
`limit=20`) around a `rg` hit, only to realize they missed the
function signature 15 lines above or the closing brace 15 lines
below—causing a second `read_file` call.

* **Fix:** When `limit > 0 && limit < 40`, clamping the minimum
  returned window (or prompting the model to read ~60–100 lines around
  a target function) eliminates back-to-back micro-reads.

### Quick Summary of Impact

| Optimization | Round-Trips Saved | Stale Risk |
| :--- | :--- | :--- |
| **Post-patch line ranges** | Skips extra reads on insert | None |
| **Mismatch context snippet** | Saves 1 read on space miss | None |
| **`-fsyntax-only` / `.o` build** | Cuts wait between hunks | None |
