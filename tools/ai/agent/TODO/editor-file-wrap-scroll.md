# File Mode, Word Wrap, Viewport Scrolling, and Alternate Screen for `ai editor`

`ai editor` today is only the zero-argument multiline prompt editor for
`ai` conversations: `editor_main` in editor.c rejects every non-flag
argument with usage and exit 2, `editor_read` wraps input at the exact
terminal column (cutting words mid-word), and repaint walks every input
row with no notion of a viewport, so a buffer taller than the screen
pushes the prompt off the top and redraws rows nobody can see. All of
it draws in the primary screen buffer, so an editing session scrolls
the caller's terminal history off and strands its own rows in the
scrollback. Four enhancements follow, in rising order of blast radius,
and they are phased so each can land on its own:

1. File mode: `ai editor [+N] FILE` fills the classic $EDITOR contract.
2. Word wrap: wrapping breaks at word boundaries instead of columns.
3. Viewport: input taller than the screen scrolls instead of growing
   past the top of the terminal.
4. Alternate screen: file mode draws on the alternate screen buffer,
   like the viewer's pager, so the session leaves the caller's screen
   and scrollback untouched.

A prior file-mode landing exists in history and was reverted the same
day it landed, with no rationale recorded in the revert message. Treat
that design as unproven: phase file mode strictly behind the
`editor_main` argument dispatch, pin the zero-argument chat mode with
regression tests before touching anything, and keep each phase in its
own commit so a repeat of that revert is one commit to unwind, not
four.

## Phase 1: file mode

Everything that spawns an external editor — git commit, crontab, and
dvtm's copymode through libexec/dvtm/dvtm-editor — wants the $EDITOR
contract: `EDITOR [args] <file>` on a tty, file rewritten in place,
exit 0 on save, non-zero on abort. dvtm-editor execs the child with
fds 0/1/2 on /dev/tty, appends its tempfile to whatever arguments it
was given (dvtm passes a vi-style `+N` line hint), and judges success
by the exit status; it also treats an unchanged mtime as "no
modifications", so a normal save satisfies it. Make `ai editor` (and
the `ai-editor` argv[0] dispatch in main.c) fill that role, so the
binary can serve as $VISUAL, $EDITOR, or DVTM_EDITOR.

- `ai editor <file>` / `ai-editor <file>`: edit the file in place.
- `ai editor +<N> <file>`: parse a leading `+<digits>` (including
  `+0`) as a line hint so it never looks like a filename; a hint past
  the end of the buffer is tolerated and clamped. `+N` without a
  file, more than one file, or any other unexpected argument: usage to
  stderr, exit 2. `--help` and `--version` keep their current
  behavior; no arguments keep the existing prompt-editing mode
  unchanged.
- Render like a file editor, not a chat composer: file mode shows no
  `[Edit]:` first-row prompt and no `[....]:` continuation tags —
  those bracketed prompts belong to the zero-argument chat mode and
  must stay there unchanged. In file mode every logical line starts
  at column 0 and every visual row wraps at the full terminal width,
  so no prompt eats columns; empty prompt strings passed to
  editor_read render exactly that.
- Load the file into the EDITOR_STANDALONE_SIZE buffer and write it
  back byte-exact: no newline conversion, no trailing-newline
  synthesis. If the content cannot round-trip — size over capacity,
  NUL bytes, input the wide-character buffer cannot represent — refuse
  before starting the UI with a clear error and a non-zero exit.
- Missing file: start from an empty buffer; create the file on accept
  only, never on abort.
- Accept: rewrite the file in place preserving its mode; a
  same-directory temp file plus rename is fine. Exit 0.
- Abort, interrupt, or error: leave the file untouched (an existing
  file must not be truncated, a missing one not created) and exit
  non-zero. dvtm-editor keeps the original capture when the editor
  exits non-zero, so the exit status is the contract.

## Phase 2: word wrap

Wrapping today is character-cell: when the layout reaches
`view.columns`, the next rune simply starts a new visual row, so
ordinary words are cut mid-word at the margin. Make `line_layout`
break at word boundaries using the primitives the C-W path already
has — `editor_word_start` for the boundary walk and
`editor_span_width` for measuring the word:

- When a rune would cross the column limit, move the whole word to the
  next visual row if the word fits within one row; a word longer than
  a row still hard-breaks at the limit rather than overflowing.
- The prompted callers keep their geometry: only the first visual row
  of a logical line carries the prompt width — `[Edit]:` on the first
  line, `[....]:` on later lines — and continuation rows start at
  column 0. File mode has no prompt: every row starts at column 0
  under one uniform wrap width. The word-boundary break must honor
  both shapes, and
  Home/End/backspace/C-K must keep tracking visual rows as the
  existing wrapped_* tests demand.
- The AppendCache streaming fast path (one plain rune appended at the
  line end echoes one byte and repaints only the rows below) assumes
  cell-width wrap. With word wrap, an appended rune near the margin
  can move its whole word to the next row, so the fast path must
  detect that case and fall back to the full re-layout walk. The
  common append far from the margin must stay on the fast path —
  do not collapse the streaming path into a full repaint on every
  keystroke.

## Phase 3: viewport scrolling

TerminalView knows the column count but not the screen height, and the
full-repaint walk emits every input row from the top. When the buffer
grows taller than the terminal, the prompt scrolls off the top and the
repaint writes rows that no longer exist on screen:

- Add terminal row count to TerminalView via TIOCGWINSZ, following the
  pattern viewer.c already uses for its pager geometry; fall back to a
  sane default when the ioctl fails, as the existing column query
  does.
- Clamp the full-repaint walk to the viewport: show the tail of the
  input, keeping the cursor row and the active line visible, and
  emit only the rows that fit.
- The cursor moves up with C-P and the line arrows; when it moves
  above the viewport, scroll the viewport up instead of letting the
  cursor leave the screen. `rows_below_cursor` and
  `step_below_input` already walk the below-input geometry for
  repaints — extend that walk to carry the viewport offset so partial
  repaints stay consistent with the clamped full repaint.
- The scroll position is derived state recomputed from the buffer and
  cursor on every render; no new persistent editor state that the
  shared call sites must reset.

## Phase 4: alternate screen

Everything the editor paints today lands in the primary screen
buffer: an editing session scrolls the caller's terminal history off
the top and leaves its own rows behind in the scrollback. viewer.c,
the pager in the same binary, already solved this: it enters the
alternate screen with one write (the DECSET 1049 switch, then clear
and home) before its first render, records that the switch
succeeded, and leaves the alternate screen on the single exit funnel
that also restores termios, guarded by that flag. File mode takes
the pattern over:

- Enter the alternate screen at file-mode startup, after argument
  and load validation and before the first render: a session that
  refuses to start (oversize, unrepresentable content) never
  switches buffers.
- Leave on every exit path (accept, abort, interrupt, error) through
  one funnel guarded by the enter flag: wrap the editor_read call
  in editor_main's file-mode branch and leave after the call
  returns, whatever the value, so a failed enter never emits a
  leave. editor_read restores termios from its own scattered return
  sites (the too-long error returns and the interrupt return among
  them), and every one of them passes back through that boundary.
  The interrupt case is covered by the existing design:
  editor_main already turns SIGINT and SIGTERM into a checked flag
  rather than a process death, so an interrupted session unwinds
  through the boundary instead of dying mid-edit, and the caller's
  screen comes back.
- Screen switching is file-mode-only: the enter and leave writes
  live in editor_main's file-mode branch, never in
  editor_read, so the zero-argument chat mode and the shared callers
  (ai.c's REPL, steering.c) keep drawing in the primary buffer
  exactly as today.
- Land after the viewport phase: the alternate screen has no
  scrollback, so without viewport scrolling a buffer taller than the
  screen would strand its top rows with no way back to them. With
  the viewport in place, clearing on entry hands it a fully owned
  screen and the scroll math needs no change.
- dvtm's vt implements the 1049 switch as the 1047 buffer switch
  plus the 1048 cursor save, so `ai editor` serving as DVTM_EDITOR
  in copymode switches within the dvtm window and restores the view
  on exit with no interop work.

## Shared-path safety

`editor_read` in editor.c is not editor-subcommand-only: ai.c's
interactive REPL calls it through `editor_set_prompt_printer`, and
steering.c calls it directly. Phases 2 and 3 change rendering for
those call sites too; phase 4's screen switching lives only in
editor_main's file-mode entry and exit, never in editor_read, so
the shared callers are untouched by construction. The zero-argument
prompt-editing behavior they
depend on must be pinned by tests before phase 2 starts, and the
existing suite (the agent REPL and steering tests) must pass
unchanged after each phase; if a phase changes what they render, the
change must be a visible improvement there, not a regression papered
over by re-baselining snapshots.

## Docs and tests

- doc/editor.md: document file mode, the +N hint, exit codes, and the
  $EDITOR / DVTM_EDITOR / ai-editor-symlink setup under "The
  standalone editor"; document word wrapping, scroll behavior, and
  alternate-screen use under the Keys and Terminal protocol sections,
  and call out that file mode renders prompt-free at full width on
  the alternate screen while the zero-argument mode keeps its
  `[Edit]:` and `[....]:` prompts in the primary buffer.
- Extend the editor stage of the agent suite (test_editor.py with the
  StrictTerminal pty harness), phased alongside the code:
  - File mode: byte-exact round-trip, abort leaves the file untouched,
    +N parsing and clamping, oversize refusal, missing file created
    only on accept, a rendering check that no `[Edit]:` or `[....]:`
    tag appears and buffer rows start at column 0, and a
    zero-argument-mode regression check.
  - Word wrap: update the wrapped_* tests to word-boundary
    expectations, plus a word kept whole at the margin and a
    row-longer word still hard-broken.
  - Viewport: an input taller than the pty keeps the cursor and tail
    visible, C-P from the bottom scrolls up, and partial repaints
    stay consistent with the clamped walk.
  - Alternate screen: the pty harness sees the buffer switch on entry
    and the restore on accept, abort, and interrupt exits, plus a
    zero-argument-mode check that buffers never switch
    (test_viewer.py's altscreen assertions model the shape).
- Each phase lands as its own commit; after each source commit rerun
  the publish build and update libexec/ai/ai as its own follow-up
  commit, per the build discipline in the ai-agent-test skill.

Status: pending
