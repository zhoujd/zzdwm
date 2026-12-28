# Find

The find side of the search pair: the `find_files` tool, the
`ai find` subcommand, and the machinery both searches share — the
sorted in-process walk with its budgets and the .gitignore
approximation. The content matcher rides the same machinery
([Grep](grep.md)); the containment every file tool shares is
[File Tools](file-tools.md)'s.

## The Walk

Both searches walk in-process, spawning no rg, fd, grep, or find
binary, so the static agent searches any host. Hidden entries and
symlinks stay out of the walk, and directory entries sort so two
runs of the same search agree. Three budgets bound a huge tree: a
20000-entry walk budget, a 48-level depth cap, and the 64 KB
output cap the file tools share (whole lines only, with a
truncation note that asks for a narrower path or glob). Each
search joins the read ledger under its root as
`path (cmd: pattern)`, so a compacted model narrows instead of
repeating the same sweep.

Entries matched by .gitignore rules are skipped when the search
root sits inside a git repository — nested .gitignore files, `!`
negation, anchoring, and directory pruning follow git's
precedence, a pattern the approximation cannot express leaves the
file visible rather than hidden, and `.git/info/exclude` with the
global excludes file never apply (rg's and fd's rule for repo
detection, too: outside a repository the ignore files are inert).

## find_files

`find_files glob [path] [type]` lists paths whose name matches an
fnmatch glob in which a bare `*` crosses directories, with an
optional `file` or `dir` type filter. A matched directory is
listed with a trailing slash and still descended — its children
may match too — and the walk root itself is never listed. The
tool runs without approval. In the TUI the `[AI finds files]`
request line and the listed paths land in the commands pane,
joining the other file tools' echoes and output there.

The glob understands `{c,h}` alternation — the idiom rg and fd
users write, which plain fnmatch reads literally and matches
nothing — expanding up to 32 alternatives before fnmatch takes
over: `*.{c,h}` covers both suffixes, and several groups expand
into their product. A brace pair without a comma, an escaped
brace, or an expansion past the bound reads literally instead,
which is exactly fnmatch's behavior, so the matcher only widens
what matched before; grep's `glob` and the `ai find` / `ai grep`
command lines ride the same expansion, including the external
engines' row filters. The .gitignore engine never expands braces:
git's own ignore patterns have no brace syntax.

## ai find

The engine also stands alone on the command line, BusyBox-style:
`ai find [-t TYPE] GLOB [PATH]` runs the same search with rows on
stdout — a directory argument is searched with rows relative to
it, a single file as itself — with find's exit contract (0 whether
or not anything matched, 1 an error, 2 a usage error), the same
caps, ignore rules, and truncation note (on stderr). The
multi-call name `ai-find` works too, so one symlinked binary
serves all the surfaces; `ai find --help` prints the details.

## The External Engine

`AI_SEARCH_ENGINE=external` — read from the environment or
`~/.ai/settings.json`, the environment winning
([Configuration](config.md)) — opts a machine into the installed
fd (fdfind on the distributions that spell it that way) instead:
same calls, same rows and caps, no approval and no shell — the
engine is forked and execed directly with the search root as its
working directory — bounded by the command timeout rather than the
walk budgets, and any trouble (missing binary, launch failure,
timeout, unhappy exit) falls back to the built-in walker mid-call,
so the model never learns which engine answered. fd's own
.gitignore handling applies in that mode, and it never receives
the glob on its command line: fd's pattern dialect matches bare
entry names rather than the relative paths the tool's glob spans —
so the glob filters the captured rows instead. Any other value —
or the switch unset in both layers — keeps the dependency-free
walk.
