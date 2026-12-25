# The Editor

The multiline editor behind every prompt: the shared key set, the
terminal protocol it speaks, and the standalone `editor` subcommand.
One buffer model and one key set drive the plain-terminal prompt of an
interactive session ([Starting](starting.md)), the TUI input window
([The TUI](tui.md)), and `ai editor` below, so muscle memory carries
between all three.

## Keys

* `C-J` opens a new line; Enter submits the whole input. Pressed from
  an upper line, Enter still submits everything, while `C-J` first
  steps to the end and opens the new line there.
* `C-A` / `C-E` move to the start or end of the line, `C-B` / `C-F`
  one rune back or forward, and `C-P` / `C-N` one line up or down,
  keeping the column when the target line is long enough. Arrow keys
  and Home/End make the same moves.
* Backspace and `C-D` delete the rune before or after the cursor.
* `C-K` kills to the end of the line — the lines below are kept;
  `C-W` kills back to the start of the word before the cursor, over
  trailing blanks first, and never past the line start; `C-U` clears
  every line of the input.

Text is UTF-8: the cursor stays on rune boundaries, a vertical move
snaps the carried column to one so multibyte text never splits, and
redraw measures each rune's display width, so double-width characters
occupy two cells. Other control keys and unrecognized escape
sequences — function keys, modified arrows — are ignored.

Two behaviors belong to the terminal path alone: backspace stops at
the line start instead of removing the line break, and `C-D` submits
at the very end of the input as in a shell — or ends an empty
conversation like EOF. In the TUI both stay plain deletes, and its
backspace may join lines at the line start.

## Terminal protocol

On a terminal the editor switches stdin to raw mode for the read and
restores it afterwards: it clears `ICANON`/`ECHO` so it owns echo and
line editing, and `ICRNL` so Enter (CR) stays distinct from `C-J`
(NL). Arrows and Home/End arrive as `ESC [` or `ESC O` sequences and
map onto the matching control keys, so they work inside multiplexers;
the `~`-parameter forms (`1`/`4`, or `7`/`8` on rxvt) map too. Piped
input cannot tell `C-J` from Enter, so it keeps the empty-line
convention instead ([Starting](starting.md)).

Rendering follows the terminal's soft wrap: a line longer than the
window wraps at the screen edge, and the editor positions the cursor
through the wrapped grid by measured rune cells, never splitting a
rune across rows. When an edit changes how many rows a line spans, it
repaints the wrapped line and clears the stale cells, so `C-A`, `C-E`,
`C-K`, and friends land where the wrapped rows actually sit — the same
layout the TUI shows. Rune widths come from a table compiled in, so a
locale without UTF-8 cannot collapse double-width runes to one cell;
a window resized mid-input keeps the width the read started with.

## The standalone editor

```sh
tools/ai/agent/ai editor
```

runs the same editor alone: it prints the hint `Multiline: C-J
newline, Enter submit.`, takes one input under an `[Edit]:` prompt
with `[....]:` continuations, and on Enter prints the edited text to
standard output, exiting with status 0. `C-C`, `C-D` on an empty
input, EOF, or an input past the 64 KiB capacity prints `[bye]` and
exits with status 130 — so it can back shell prompts and capture
scripts. Stdin that is not a terminal is an error (exit 1), `--help`
prints the key list and `--version` the version banner (both exit 0),
and more than one argument prints usage to stderr (exit 2).

## The standalone editor as $EDITOR

With a file argument the same binary becomes a conventional editor,
fulfilling the `$EDITOR` contract: `ai editor NOTES.md` (or
`ai-editor NOTES.md` — an `ai-editor` symlink dispatches on the
binary's own name) loads the file into the 64 KiB buffer — or starts
empty when the file is missing — shows the same `[Edit]:` UI seeded
with the text, and on Enter writes it back to the path byte for byte:
no newline conversion, no synthesized trailing newline, the mode bits
preserved. A leading or trailing `+<N>` argument (as `dvtm-editor`
passes it, e.g. `ai editor +12 NOTES.md`) starts the cursor on line
N, clamped to the last line; the file is created on accept only, so
aborting a missing-file session leaves nothing on disk. Typical
setup:

```sh
ln -s .../ai "$HOME/bin/ai-editor"
export VISUAL="$HOME/bin/ai-editor"   # or EDITOR, DVTM_EDITOR
```

Exit codes: 0 after a save; 130 on abort (`C-C`, `C-D` on an empty
buffer, EOF, interrupt — each prints `[bye]`, and the file is left
exactly as it was); 1 when the file cannot be loaded or saved or
stdin is not a terminal; 2 on usage errors. Content that could not
round-trip — larger than 64 KiB, containing NUL bytes, or not valid
UTF-8 — is refused with a clear error before any UI starts, so a
binary file is never silently mangled.
