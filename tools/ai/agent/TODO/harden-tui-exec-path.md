# Harden TUI Exec Path Resolution

Status: complete and validated. The resolver moved to execpath.c
(declared in execpath.h, linked into `ai` alongside tui.c): a
/proc/self/exe result that fills the buffer, or one with no '/', now
returns NULL and tui_main prints `error: unable to locate the ai
executable` and exits 1 before ncurses starts — no PATH fallback, as
proposed. test-execpath owns the boundary matrix; test_agent.py pins
the deep-directory case end to end.

Goal:

- The TUI's agent-path resolver must not write past its buffer, and
  must not silently use a truncated path when /proc/self/exe is
  longer than the 4 KiB buffer.

Evidence (source audit, 2026-12-08):

- tui.c agent_executable_path (called with executable_path[4096])
  does readlink ("/proc/self/exe", buffer, capacity - 1), sets
  buffer[length] = 0, then strcpy (slash + 1, "ai"). readlink returns
  capacity - 1 exactly when the path was truncated; the code ignores
  that case. If truncation lands right after a '/', strcpy appends
  "ai\0" up to two bytes past the end of the 4096-byte buffer, and
  even when it fits the resolved path is wrong, so execv runs a
  nonexistent path and the spawned agent exits 127.

## Proposals

1. Treat length == capacity - 1 as failure (readlink cannot
   distinguish an exact fit from truncation, so a target that long is
   rejected): the resolver returns NULL and tui_main reports through
   its existing clean-error site — the "unable to locate the ai
   executable" exit 1. No PATH fallback: execv does not search PATH,
   and a PATH hit could pair this TUI with a stale or different
   backend when the sibling resolution exists to keep the pair in
   lockstep; a path past the buffer is pathological anyway.
2. Replace the strcpy with a bounds check that at least four bytes of
   room remain after the last '/' before copying "ai".

## Tests

- test/test_execpath.c links execpath.c alone (no editor, jobs, or
  ncurses objects) and drives the boundary matrix against synthetic
  link paths: a target one byte short of the buffer resolves to the
  sibling `ai` with the directory prefix preserved, a target that
  fills the buffer returns NULL with the canary byte past the buffer
  untouched, and a target with no '/' fails the same way. Runs as
  `test-execpath` under `make test`.
- test_agent.py copies the binary to a directory chain whose
  /proc/self/exe path is exactly 4095 bytes — the shallowest the
  4096-byte buffer must refuse — and asserts exit 1 with
  `unable to locate the ai executable`; at 4094 bytes the message
  must not appear, proving the refusal tracks the path length rather
  than any no-terminal failure.
