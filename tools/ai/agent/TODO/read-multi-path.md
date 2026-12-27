# Multi-path read_file

Status: open

## Problem

The model can already batch several read_file calls in one assistant
turn, so a multi-file survey costs one round — but every call still
costs its own tool-result message, and the conversation window folds
by message count (MAX_MESSAGES in msg.c): eight batched reads are
nine messages where one read is two. The fold drops an assistant
tool-call message together with its tool replies, so a batched
round leaves the window as a group either way — nine slots for the
separate calls, two for a paths array, and the seven slots of other
work the array saves survive every fold. Survey runs show the churn
that follows — after a fold the pinned reads fall out of the window
and the model re-reads, and re-greps, files it already held, spending
rounds rebuilding context a moment old. grep's context rows collapsed
search-plus-follow-up-read into one call; a multi-path read collapses
survey reads the same way, and makes reads symmetric with
search_replace, which already patches several files in one call.

## Goal

read_file accepts several paths in one call and answers with one
reply: per-file sections in call order inside the tool's shared
output budget, a status naming each file's returned range, and every
path joining the read ledger. One call then pins the exact lines a
multi-file patch needs.

## Requirements

- Schema: an additive `paths` array (two through eight entries, each
  a workspace-relative path) beside the existing `path`. Both fields
  given, an array outside the entry range, or a non-string entry is a
  malformed-argument error the model can see and correct in one
  round, the way the other tools' argument checks behave.
- One reply: file sections in call order, each with read_file's
  tab-numbered line shape, the sections sharing the 64 KiB output
  budget; the status names each file's lines-returned range the way
  the single-path status names one.
- Containment: every path resolves against the workspace roots under
  the same rules and refusal shape as the single-path form; a refusal
  names the path that failed.
- Ledger: every read path joins the [read this session] ledger.
- One missing or unreadable file in the set: decide and document —
  whole-call error, or readable files returned with the failure named
  per file. search_replace's partial-apply precedent argues for the
  latter, but the run decides and records the choice.
- Per-entry offset/limit windows are out of scope for this cut: the
  whole-region read guidance already steers away from narrow windows.
- The system prompt's batching line learns the new form, and
  file-tools.md documents it.

## Tests

- Tool level: several paths in one call with sections in order, the
  shared cap truncating with per-file ranges in the status, ledger
  entries for every path, malformed arrays (both fields, one entry,
  nine entries, a non-string) erroring visibly, and the
  missing-file behavior pinned by a test.
- The single-path form behaves exactly as before.
