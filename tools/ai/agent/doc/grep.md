# Grep

The content matcher of the search pair: the `grep` tool and the
`ai grep` subcommand, riding the walk, the .gitignore rules, the
glob with its `{c,h}` alternation, and the budgets
[Find](find.md) documents.

## grep

`grep pattern [path] [glob] [case_fold] [context]` searches file
contents line by line with a POSIX extended regular expression
(`case_fold` lower-cases the comparison), reporting matches as
`path:line:text` relative to the search root. Binary files are
detected and skipped whole, never matched through their printable
stretches, and lines longer than the 64 KB line limit are skipped
unmatched — matching a truncated line could report a false hit or
miss a real one past the cut. The tool runs without approval. In
the TUI the `[AI greps]` request line and the match rows land in
the commands pane, joining the other file tools' echoes and
output there.

`context` (0-16, larger values clamp) asks for that many lines
around each match in the same reply: context rows keep the
`path:line:text` shape, a `--` row separates disjoint groups, and
the status still counts matches only. One call then pins the exact
lines a `search_replace` SEARCH block needs — the same
five-lines-around-a-near-miss service the patch error gives on
failure, moved ahead of the patch instead of after it. Context
rows count against the output cap but never as matches; a
neighbor line longer than 4 KB is skipped as context (a match row
is never buffered, so matches keep the full 64 KB line limit).

## ai grep

The engine also stands alone on the command line, BusyBox-style:
`ai grep [-i] [-g GLOB] [-C N] PATTERN [PATH]` runs the same
search with rows on stdout — a directory argument is searched with
rows relative to it, a single file as itself — with grep's exit
contract (0 a match, 1 none, 2 an error), the same caps, ignore
rules, and truncation note (on stderr). `-C N` asks for context
rows exactly like the tool's `context`, with the same clamp; a
negative count is a usage error. The multi-call name `ai-grep`
works too, so one symlinked binary serves all the surfaces;
`ai grep --help` prints the details.

## The External Engine

With `AI_SEARCH_ENGINE=external` ([Find](find.md) for the switch
and the fall back) host rg answers instead: forked and execed
directly, never a shell, with rg's own .gitignore handling in
force. rg never receives the glob on its command line — rg ranks a
whitelisting `--glob` above .gitignore, which would un-ignore
files — so the glob filters the captured rows instead, and a
second cheap `rg --files` pass counts the searched files for the
status line's tally. A pattern rg rejects but the POSIX engine
accepts comes back through the built-in walker. A grep with
context rides the built-in walker outright: rg's `-C` stream
carries match and context rows in one shape, so the row filter
would count neighbors as matches and the tallies would lie.
