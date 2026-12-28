# File Tools

The path-based file tools: `read_file`, `list_dir`, `grep`,
`find_files`, `search_replace`, and `write_file`. The search pair —
both tools and their `ai grep` and `ai find` command-line forms —
has its own pages: [Find](find.md) for the walk, the .gitignore
rules, and find_files; [Grep](grep.md) for the content matcher.

The file tools work directly on paths instead of shell strings.
`read_file path [offset] [limit]` returns tab-numbered lines from one
workspace file (the same lines stream to your terminal, so nothing is
concealed) — one reply carries up to 64 KiB, well over a thousand lines
of source, so a target region is one call, not a stack of narrow
windows, and the status names the exact range returned — and a
`paths` array of two to eight entries reads several whole files in one
reply: sections return in call order inside the same 64 KiB budget,
each headed by its own status naming that file's range, an unreadable
member becomes a per-file `Error` section while the readable files
still return, a path outside the granted roots refuses the whole call
with the refusal naming it, and `offset`/`limit` pair with the
single-path form only. Only files whose sections returned rows join
the [read this session] ledger, so a section the budget exhausted
stays available for a later single-path read —
`list_dir path` returns sorted entries with type and size, and
both run without approval. `grep` takes a `context` count (0-16)
that pulls the lines around each match into the same reply
([Grep](grep.md)), pinning exact SEARCH text without a follow-up
read_file. `search_replace` edits files
with whole-line SEARCH/REPLACE hunks: the file path on its own line, then
`<<<<<<< SEARCH`, the exact existing lines, `=======`, the replacement
lines, and `>>>>>>> REPLACE`. Each SEARCH block must match exactly one
location (add surrounding lines to disambiguate), an empty SEARCH block
creates the file, and an empty REPLACE block deletes the matched lines;
several hunks and several files fit in one call, and a create hunk into a
directory chain that does not exist yet builds the chain when the patch
applies. `write_file path content` creates a new whole file in one shot
through the same machinery: the patch is shown, approved, scope-checked,
undo-journalled, and written atomically like any search_replace patch,
missing parent directories are built at apply time, the file ends with
exactly one trailing newline, an existing target is refused with a
pointer back to search_replace, and the content must hold no whole
`<<<<<<< SEARCH`, `=======`, or `>>>>>>> REPLACE` line — keep it well
under the 16 KB argument cap and build anything larger from hunks
instead. The patch is shown before
anything runs, then the choice is `a` allow, `s` steer without applying,
`n` refuse, or `f` allow and enable full access for the rest of the session
(`--full-access` skips the prompt). Every file-tool path — reads included —
is resolved against the workspace root with symlinks followed and must stay
inside it or inside one of the granted extra roots (doc/workspace.md:
`/tmp` read-write, `~/.ai/projects` read-only, plus the operator grants),
regardless of `--full-access`; reads, listings, and searches accept every
root, while `search_replace` and `write_file` accept the read-write roots
only, and a refusal names
every granted root with its mode. A patch is scope-checked before
the approval prompt, so a violating patch is never half-applied. When a
later hunk fails, earlier files in the same call stay patched while the
failing file's own earlier hunks roll back, and the error reports both,
alongside guidance to re-read the file and copy the lines exactly. A
SEARCH block that matches only apart from its whitespace gets an error
that names the line and quotes it with tabs rendered as `\t`, plus the
five lines around the near miss numbered like read_file output, so a
tab-versus-space slip is fixed in one retry without a recovery read. A
successful patch's status names each hunk's lines as they stand after
the patch (`hunk 1: lines 120-185, hunk 2: line 410`), pointing the next
edit straight at the shifted offsets; a patch that touched several files
drops the detail instead of mixing line numbers across files.
