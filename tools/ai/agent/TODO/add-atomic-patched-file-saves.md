# Add Atomic Patched File Saves

Status: done (2026-12-08) — implemented proposal 1 (temp file + fsync + rename) in `save_patched_file`; tests `test_apply_patch_atomic_save_of_shrinking_file` and `test_apply_patch_atomic_save_failure_keeps_original` cover the shrink case (no temp leftovers) and the read-only-directory failure case (original file byte-for-byte unchanged, skipped as root); maintainer-review decisions are recorded under "Review decisions".

## Review decisions (2026-12-08 maintainer review)

- Read-only targets are replaceable, by design: rename() needs write
  permission on the target's directory, not on the file, so an
  existing 0444 file in a writable directory is now patchable where
  the old fopen (resolved, "wb") in-place write failed with EACCES
  (non-root). The widening is intended — apply_patch approval is the
  real guard, and a read-only bit on a file inside a writable
  directory was never a boundary, because directory write permission
  already allowed unlink-and-recreate. Pinned by
  test_apply_patch_replaces_read_only_file_in_writable_dir, which
  patches a 0444 file in a writable directory and asserts the patched
  content landed with the mode still 0444 (save_patched_file fchmods
  the temp file to the original's mode before renaming).
- Accepted residual: a hard kill between temp-file creation and
  rename leaves a .tmp.<pid> sibling that the unlink-on-failure
  paths cannot cover (the process is gone) and the model will see it
  in list_dir. No clean fix exists — an opportunistic sweeper could
  unlink another live process's in-flight temp file — so the rare
  leftover is accepted.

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
- Patch an existing read-only (0444) file in a writable directory and
  assert the new content landed with the mode preserved.
