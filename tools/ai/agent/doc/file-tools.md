# File Tools

The path-based file tools: `read_file`, `list_dir`, `grep`, `find_files`,
`search_replace`, and `write_file`.

The file tools work directly on paths instead of shell strings.
`read_file path [offset] [limit]` returns tab-numbered lines from one
workspace file (the same lines stream to your terminal, so nothing is
concealed), `list_dir path` returns sorted entries with type and size, and
both run without approval. `grep pattern [path] [glob] [case_fold]`
searches file contents line by line with a POSIX extended regular
expression (`case_fold` lower-cases the comparison), reporting matches as
`path:line:text` relative to the search root, and `find_files glob
[path] [type]` lists paths whose name matches an fnmatch glob in which a
bare `*` crosses directories, with an optional `file` or `dir` type
filter; both also run without approval. Both walk in-process, spawning no
rg, fd, grep, or find binary, so the static agent searches any host;
hidden entries and symlinks stay out of the walk, binary files are
detected and skipped by grep, entries matched by .gitignore rules are
skipped when the search root sits inside a git repository — nested
.gitignore files, `!` negation, anchoring, and directory pruning follow
git's precedence, a pattern the approximation cannot express leaves the
file visible rather than hidden, and `.git/info/exclude` with the global
excludes file never apply (rg's and fd's rule for repo detection, too:
outside a repository the ignore files are inert) — and both share the
64 KB output cap (whole
lines only, with a truncation note that asks for a narrower path or glob),
a 20000-entry walk budget, and a 48-level depth cap. Each search joins the
read ledger under its root as `path (cmd: pattern)`, so a compacted model
narrows instead of repeating the same sweep.
`AI_SEARCH_ENGINE=external` opts a machine into the installed rg and
fd instead: same calls, same rows and caps, no approval and no shell —
the engines are forked and execed directly with the search root as
their working directory — bounded by the command timeout rather than
the walk budgets, and any trouble (missing binary, launch failure,
timeout, unhappy exit) falls back to the built-in walker mid-call, so
the model never learns which engine answered. rg's own .gitignore
handling applies in that mode, and neither engine receives the glob on
its command line: rg ranks a whitelisting `--glob` above .gitignore,
which would un-ignore files, and fd's pattern dialect matches bare
entry names rather than the relative paths the tool's glob spans — so
the glob filters the captured rows instead, and a pattern rg rejects
but the POSIX engine accepts comes back through the built-in walker. The default — the variable unset or any other
value — keeps the dependency-free walk.
Both engines also stand alone on the command line, BusyBox-style:
`ai grep [-i] [-g GLOB] PATTERN [PATH]` and
`ai find [-t TYPE] GLOB [PATH]` run the same search with rows on
stdout — a directory argument is searched with rows relative to it, a
single file as itself — with grep's exit contract (0 a match, 1 none,
2 an error; find exits 0 unless an error), the same caps, ignore
rules, and truncation note (on stderr), and the same
`AI_SEARCH_ENGINE` switch. The multi-call names `ai-grep` and
`ai-find` work too, so one symlinked binary serves all the surfaces;
`ai grep --help` and `ai find --help` print the details.
`search_replace` edits files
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
