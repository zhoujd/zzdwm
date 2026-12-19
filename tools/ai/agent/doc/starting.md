# Starting

Interactive sessions and the line editor they type into. For the ncurses UI see [The TUI](tui.md); for single requests see [One-Shot Mode](one-shot.md).

```sh
tools/ai/agent/ai
```

In the TUI and on a terminal, the interactive editor takes multiline input
with `C-J` for a newline and Enter to submit, and edits with the Emacs-style
keys `C-A`/`C-E` (line ends), `C-B`/`C-F` (char moves), `C-P`/`C-N`
(line moves), backspace/`C-D` (deletes), `C-K`/`C-W` (kill to
line end or word start), and `C-U`, which clears every line of the input.
Arrow keys and Home/End make the same moves on a terminal (in both the
`ESC [` and `ESC O` forms, so they work inside multiplexers). The full
key reference, the terminal protocol, and the standalone `ai editor`
subcommand are in [The Editor](editor.md). With piped
input (and in the TUI, which drives
`ai` through a pipe), input ends with an empty line instead. `/new`
starts a fresh conversation, while `/exit` and `/quit` leave the program.
`/file <path>` attaches a text file to the next prompt, the interactive
counterpart of `-f`, and `@ <path>` is the same shorthand `!` is for shell
commands. The queued file joins the next request with the same wrapper and
limits as a `-f` file, the queue empties after one prompt, and a missing
file is reported at the command itself instead of breaking the request.
A leading `~` expands to `$HOME`, since the typed line never passes
through a shell the way a `-f` argument does.
