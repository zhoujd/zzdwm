# Harden TUI Exec Path Resolution

Status: open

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

- Parameterize the resolver on the link path so it is testable, then
  point it at a symlink whose target is exactly capacity - 1 bytes
  ending in '/': assert a clean failure and no write past the buffer
  (canary byte).
- Normal case: target /some/dir/tui resolves to /some/dir/ai with the
  directory prefix preserved.
