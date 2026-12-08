# Add Atomic Patched File Saves

Status: open

Goal:

- apply_patch's save path must never leave a target file half-written.
  A crash, disk-full, or kill between open and close currently
  truncates the very file the tool was editing, destroying data the
  model cannot recover.

Evidence (source audit, 2026-12-08):

- tool.c save_patched_file opens the resolved target with
  fopen (resolved, "wb") and writes in place: truncate-on-open, one
  fwrite, fflush, fclose. Any interruption between open and close
  leaves the target file truncated or partial.
- No atomic-write primitive exists anywhere in the non-vendored
  sources: grep for rename/fsync/mkstemp/tmpfile over *.c *.h matches
  nothing outside cJSON/tinylisp. The read side already has matching
  discipline — load_patchable_file rejects oversized files (EFBIG)
  and embedded NUL bytes (EILSEQ) — but the write side has none.

## Proposals

1. Write to a sibling temporary file and rename over the target:
   fopen ("<resolved>.tmp.<pid>", "wb"), fwrite, fflush, fsync,
   fclose, then rename (temp, resolved); unlink the temp file on any
   failure. rename within the same directory is atomic, so a reader
   sees either the old content or the new content, never a partial
   file. The temp file must live in the target's directory anyway
   because rename across filesystems fails with EXDEV.
2. Cheaper partial step if proposal 1 is rejected: open with "r+b",
   write, and ftruncate to the new length only after a successful
   write, so a crash leaves the original bytes plus trailing garbage
   instead of a truncated file. Still not atomic for shrinking
   edits.

## Tests

- Patch a file whose content shrinks; assert the file on disk equals
  the expected result and no *.tmp.* sibling remains.
- Force a failure (make the target directory read-only, skipping
  when tests run as root) and assert the original file is
  byte-for-byte unchanged after the failed patch.
