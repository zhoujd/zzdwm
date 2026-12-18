# File Tools

The path-based file tools: `read_file`, `list_dir`, and `search_replace`.

The file tools work directly on paths instead of shell strings.
`read_file path [offset] [limit]` returns tab-numbered lines from one
workspace file (the same lines stream to your terminal, so nothing is
concealed), `list_dir path` returns sorted entries with type and size, and
both run without approval. `search_replace` edits files with whole-line
SEARCH/REPLACE hunks: the file path on its own line, then
`<<<<<<< SEARCH`, the exact existing lines, `=======`, the replacement
lines, and `>>>>>>> REPLACE`. Each SEARCH block must match exactly one
location (add surrounding lines to disambiguate), an empty SEARCH block
creates the file, and an empty REPLACE block deletes the matched lines;
several hunks and several files fit in one call. The patch is shown before
anything runs, then the choice is `a` allow, `s` steer without applying,
`n` refuse, or `f` allow and enable full access for the rest of the session
(`--full-access` skips the prompt). Every file-tool path — reads included —
is resolved against the workspace root with symlinks followed and must stay
inside it or inside one of the granted extra roots (doc/workspace.md:
`/tmp` read-write, `~/.ai/projects` read-only, plus the operator grants),
regardless of `--full-access`; reads and listings accept every root, while
`search_replace` accepts the read-write roots only, and a refusal names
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
