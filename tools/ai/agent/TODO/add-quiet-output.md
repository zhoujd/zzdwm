# Add Quiet Output

Status: done (2026-12-02); revised same day — the fold hides the output
entirely and works in the TUI too.

Goal:

- The plain-terminal run streams every AI command's output live; one long
  build scrolls the conversation away. `/quiet` hides it on screen so the
  tty stays a clean conversation view, focused on user and AI thoughts.
- Only the output hides: the command line and the exit status stay
  visible, so the human still sees what ran and how it ended.
- The fold is display-only: the model's bounded tail (3 KiB) is unchanged,
  so context and steering lose nothing.
- `!` commands the human typed never fold — they asked for that output.
- `--quiet` starts the session folded, so one-shot `-e` runs keep readable
  logs.
- Hiding command output means the same thing in the TUI: the backend folds
  there too, the command pane keeps its command lines and fold markers,
  and `F2` remains the separate way to hide the whole pane.

Implementation sketch:

- State lives in the print seam (`util.c`): `print_set_quiet` /
  `print_quiet`, beside the styling and partial-line state it controls.
- `print_folded_output` prints one marker line — total bytes, a short
  caller state text (`exit status %d`, `still running`) and the `/quiet`
  reminder. No output bytes reach the screen; the command line was already
  printed and the marker carries the status.
- `run.c` skips the live echo in `capture_chunk` while quiet (the capture
  still records every byte; shell-mode commands are exempt via
  `shell_direct`), swaps the `[command output]` / `[task output]` headers
  for their folded variants, and prints the fold once the exit status is
  known. Job log tails (`ai.c`) fold the same way, with the job state as
  the marker text.
- `/quiet` toggles in the backend prompt loop next to `/force`, in every
  mode: the reply is `[quiet mode is now ON/OFF; ...]`, styled and routed
  like the force-mode notices. `--quiet` is parsed in `cli.c`, applied in
  `setup_terminal` (no `--ui` exemption anymore), and noted in the startup
  banner — which `ai tui --quiet` forwarding makes the visible proof the
  flag reached the backend.
- The TUI forwards `--quiet` verbatim in its backend argv, routes the
  folded headers, markers, and quiet-mode notices to the right panes, and
  documents the option in `ai tui --help`.
- Tests: the fold shows the marker and the command line and hides every
  output byte while the model's tool result keeps them; `--quiet` folds
  from the banner on; the toggle restores the full stream; shell-mode
  commands never fold; the TUI toggles for real; `ai tui --quiet` shows
  the banner line.
