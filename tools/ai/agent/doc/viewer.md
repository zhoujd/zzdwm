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

The keys follow `less`:

* `j`, `C-N`, Enter and Down scroll one line down; `k`, `C-P`, `y`
  and Up scroll one line up.
* Space, `f`, `C-F` and PgDn scroll one page down; `b`, `C-B` and
  PgUp scroll one page up.
* `d` and `C-D` scroll half a page down; `u` and `C-U` half a page
  up.
* `g` and `<` jump to the first line; `G`, `>`, End and Home jump to
  the last.
* `q`, Esc and `C-C` quit — status 0 for `q` and Esc, 130 for `C-C`
  and a signal.
* `s` saves the buffer to a log file: the view prompts for the path
  on its status line, Enter saves, Esc or `C-C` cancels.
* `:` opens a command prompt on the status line: `:q` quits, `:g` and
  `:G` jump to the first or last line, and `:<number>` jumps to that
  hard line.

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
view loop, so a quit never leaves the terminal in a broken state. The
view draws on the alternate screen buffer (`?1049`): the content that
was on the screen before the view stays untouched in the primary
buffer and comes back when the view leaves, so paging a file never
litters the scrollback.
