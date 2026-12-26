# The Viewer

The read-only pager behind the `ai viewer` subcommand: one command
line, one key set, and the hand-off to an external pager. The TUI
opens it with F6 to read a pane's dump ([The TUI](tui.md)), and
`ai editor --view FILE` is a thin delegate that reaches the same code
([The Editor](editor.md)), so the two entry points always agree.

## Usage

`ai viewer FILE` pages FILE read-only in the terminal; `ai viewer -`
pages standard input instead. Called with no argument it prints the
usage summary on stderr and exits with status 2. `--help` shows the
option and key list, and `--version` prints version information.

## Keys

* `C-N` / `C-P` / `j` / `k` and the arrow keys scroll one line down
  or up.
* Space, `C-F`, `C-B`, `b`, PageUp and PageDown scroll one page.
* `g`, `G`, Home and End jump to the first or last line.
* `q`, Esc, `C-C` and `C-D` quit — status 0 normally, 130 when a
  signal ended the view.

## External pager

When the `AI_PAGER` environment variable is set to a non-empty value,
the viewer does not page the file itself: it runs that command with
the file instead, and the pager's exit status becomes the viewer's.
This is how the viewer stays out of the way when a preferred pager is
already configured.

## Exit status

0 on a clean quit, 1 when the file cannot be opened or read, 2 when
the argument is missing, and 130 when a signal ended the view.

## Terminal protocol

On a terminal the viewer switches stdin to raw mode for the read so
it owns echo and line editing, and restores the original terminal
before exiting — including when SIGINT or SIGTERM interrupts the
view loop, so a quit never leaves the terminal in a broken state.
