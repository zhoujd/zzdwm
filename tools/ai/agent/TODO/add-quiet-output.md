# Add Quiet Output

Status: done (2026-12-02)

Goal:

- The plain-terminal run streams every AI command's output live; one long
  build scrolls the conversation away. `/quiet` folds it on screen so the
  tty stays a clean conversation view, focused on user and AI thoughts.
- The fold is display-only: the model's bounded tail (3 KiB) is unchanged,
  so context and steering lose nothing.
- `!` commands the human typed never fold — they asked for that output.
- `--quiet` starts the session folded, so one-shot `-e` runs keep readable
  logs.

Implementation sketch:

- State lives in the print seam (`util.c`): `print_set_quiet` /
  `print_quiet`, beside the styling and partial-line state it controls.
- `print_folded_output` prints one marker line — total bytes, a short
  caller state text (`exit status %d`, `still running`), the `/quiet`
  reminder — then the last 512 bytes of the capture, stepped to a line
  boundary so the peek reads as whole lines. Sanitization is unchanged, so
  control bytes still render as `\xNN`.
- `run.c` skips the live echo in `capture_chunk` while quiet (the capture
  still records every byte; shell-mode commands are exempt via
  `shell_direct`), swaps the `[command output]` / `[task output]` headers
  for their folded variants, and prints the fold once the exit status is
  known. Job log tails (`ai.c`) fold the same way, with the job state as
  the marker text.
- `/quiet` toggles in the backend prompt loop next to `/force`; in `--ui`
  mode it only names `F2`, because the TUI pane feed must keep streaming
  and the TUI owns its layout. `--quiet` is parsed in `cli.c`, applied in
  `setup_terminal` behind the same `!ui_mode` guard, and noted in the
  startup banner (plain tty only, so the TUI's tail-visible banner is
  unaffected).
- Tests: fold shows marker plus tail and hides early lines while the
  model's tool result keeps them; `--quiet` folds from the banner on;
  the toggle restores the full stream; shell-mode commands never fold;
  the TUI names `F2`.
