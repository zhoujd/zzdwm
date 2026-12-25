# External File Mode for `ai editor`

`ai editor` currently only works as the zero-argument multiline prompt
editor for `ai` conversations: `editor_main` in editor.c rejects every
non-flag argument with usage and exit 2. Everything that spawns an
editor - git commit, crontab, and dvtm's copymode via dvtm-editor -
instead wants the classic $EDITOR contract: `EDITOR +<N> <file>` on a
tty, file rewritten in place, exit 0 on save, non-zero on abort. Make
`ai editor` (and the `ai-editor` argv[0] symlink dispatch in main.c)
fill that role, so the standalone binary can serve as $VISUAL, $EDITOR,
or DVTM_EDITOR.

## Interface

- `ai editor <file>` / `ai-editor <file>`: edit the file in place.
- `ai editor +<N> <file>`: dvtm-editor.c execvp's the editor with argv
  [editor, "+N", path] (leading +N, vi-style), where dvtm passes
  `vt_content_start + 1` as N. Parse `+<digits>` (including `+0`) as a
  line hint so it never looks like a filename; a hint past the end of
  the buffer is tolerated. `+N` without a file, more than one file, or
  any other unexpected argument: usage to stderr, exit 2. `--help` and
  `--version` keep their current behavior.
- No arguments: the existing prompt-editing mode, unchanged.
- dvtm-editor runs the child with fds 0/1/2 on /dev/tty, so the
  existing isatty(stdin) requirement stands.

## Semantics

- Missing file: start from an empty buffer; create the file on accept
  only, never on abort.
- Load the file into the EDITOR_STANDALONE_SIZE (64 KiB) buffer and
  write it back byte-exact: no newline conversion, no trailing-newline
  synthesis. If the content cannot round-trip exactly - size over
  capacity, NUL bytes, invalid UTF-8 for the wide-character buffer -
  refuse before starting the UI with a clear error and a non-zero
  exit.
- Accept (submit): rewrite the file in place preserving its mode; a
  same-directory temp file plus rename is fine. Exit 0.
- Abort, interrupt, or error: leave the file untouched (an existing
  file must not be truncated, a missing one not created) and exit
  non-zero. dvtm-editor keeps the original capture when the editor
  exits non-zero, so the exit status is the contract.

## Docs and tests

- doc/editor.md: document file mode, the +N hint, exit codes, and the
  $EDITOR / DVTM_EDITOR / ai-editor-symlink setup.
- Extend the editor stage of the agent suite with: byte-exact
  round-trip, abort leaves the file untouched, +N parsing, oversize
  refusal, missing file created only on accept, and a no-argument-mode
  regression check.

Status: pending
