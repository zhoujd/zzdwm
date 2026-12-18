# Extra directories and the settings.json config

Status: done (landed: the registered-roots module (roots.c, roots.h)
holds the built-in pair — /tmp read-write, ~/.ai/projects read-only —
plus the operator grants from permissions.additionalDirectories
(config.c) and --add-dir (cli.c, forwarded by tui.c to the backend it
re-execs), registered once from ai.c after the -C realpath and before
the workspace chdir; tool.c's confine (tool_confine_path,
tool_confine_writable_path), run.c's contains_outside_path, and
landlock_apply all read the registered list, and the single
memory-directory exemption is retired; config.c reads
~/.ai/settings.json with hard errors for malformed JSON, unknown keys,
and unknown permissions members, keeps the legacy ~/.ai/config working
with a one-time notice, and --init-config scaffolds live defaults.
One deviation from the proposal: the banner's Extra directories line
prints only when an operator grant widens the built-ins — the TUI
thoughts pane shows only the banner's tail, and an unconditional row
scrolled the model/timeout line out of view for every run, the same
height budget the --quiet line already respects. Verified by the
pinned test clusters; the maintainer reruns the full suite later.)

Goal:

- The workspace scope under -C is closed by four layers, all keyed on
  one root: the file-tools confine (tool_confine_path, tool.c,
  called from every tool_* with the scope root dispatch.c passes
  the handlers), the lexical command filter (contains_outside_path,
  run.c, enforced by run_validate_workspace_command at
  run.c), Landlock (landlock_apply, landlock.c, applied at
  run.c and jobs.c), and the CLI/config surface that feeds
  them. Nothing outside the workspace root — except the single
  read-only memory-directory exemption for read_file (tool.c)
  and Landlock's /tmp scratch rights (landlock.c) — is reachable
  by the model.
- The /tmp story shows why that closedness needs an operator-granted
  valve. The system prompt directs the model to "Put scratch files,
  test binaries, and logs in /tmp (never in the workspace)"
  (prompt.c) — but under -C the model cannot name a /tmp path at
  all: file tools refuse it ("resolves outside the workspace scope",
  tool.c), and the lexical filter blocks any absolute path token
  outside the root (a command like `echo x > /tmp/scratch` never
  runs). Landlock's /tmp grant only serves implicitly created
  temporaries — mktemp without an argument, compiler temporaries —
  because those never appear as a path token in the command string;
  the one working scratch route is shell indirection (`f=$(mktemp)`).
  The prompt's instruction is effectively unreachable by name.
- The repo-root doc/AI.md already sketches the feature — a settings
  file with a permissions.additionalDirectories list, plus a repeatable
  --add-dir flag. The config today is ~/.ai/config, KEY=VALUE lines
  whose keys are exactly the environment names (config.c, the key
  config.c, sixteen-key and 512-value caps, unknown key a hard
  error), read as the third of four precedence layers — command line,
  environment, file, built-in defaults (doc/config.md), scaffolded
  by --init-config with every key commented out. The settings file
  moves to ~/.ai/settings.json in the JSON shape doc/AI.md sketches;
  cJSON is already vendored (cJSON.c), so no new parser dependency.

Proposal:

- Roots carry a mode: read-write or read-only. Two are built in by
  default, both chosen because they align layers that already
  disagree: /tmp is a read-write scratch root (Landlock already
  grants terminal children exactly that, landlock.c — read-write,
  make/remove, no exec — and the system prompt already directs
  scratch there, prompt.c, so the file tools and the lexical filter
  stop being the two dissenting layers; /tmp staying non-exec keeps
  planted binaries unrunnable), and ~/.ai/projects is a read-only root
  (it generalizes today's single read-only memory-dir exemption,
  tool.c, to the whole projects tree — transcripts and
  memories readable — and retires the special case). ~/.ai itself
  stays out: config holds the endpoint URL and is better left beyond
  read_file's reach.
- ~/.ai/settings.json replaces ~/.ai/config. The ten environment-name
  keys keep their names and string semantics at the top level (the
  values parse exactly as the KEY=VALUE lines did, so the four-layer
  precedence and every existing setting carry over unchanged); the new
  permissions object holds additionalDirectories, an array of path
  strings granted read-write, with ~ expanded against $HOME as
  doc/AI.md's example ("~/.ai") specifies. Unknown top-level keys and
  unknown permissions members stay hard errors — a silently ignored
  typo is a setting that quietly never applies. Malformed JSON is the
  same hard error a malformed KEY=VALUE line is today.
- Legacy compatibility: when ~/.ai/settings.json does not exist but
  ~/.ai/config does, the old file is read as before and a one-time
  notice names the migration. Nothing breaks on upgrade.
  --init-config scaffolds the new file; JSON has no comments, so the
  commented-out-every-default template idea does not carry over — the
  scaffold shape (live defaults, empty permissions, or a minimal
  skeleton) is the run's call, pinned with a test.
- `--add-dir <path>`, repeatable (cli.c, the parse_*_flag pattern at
  cli.c), grants read-write and appends to the settings list.
  Each path is realpath'd at startup exactly the way -C is — against
  the launch directory, before the workspace chdir (enter_workspace
  ai.c realpaths then chdirs), so a relative --add-dir like
  ../shared-lib means the sibling of the launch shell's directory,
  not the sibling of the workspace. An unresolvable path is a
  startup error, not a silent skip. Extra directories only mean
  something under -C: without a workspace scope nothing is confined,
  so the flag is accepted and inert there.
- The roots ride as registered module state, not new externs — the
  request_configure precedent (request.c) is the shape. One
  registration point after enter_workspace settles the realpaths; the
  confine, the lexical filter, and Landlock all read the registered
  list. Which module owns the list (tool.c, run.c, or a small shared
  one) is the run's call; the constraint is narrow functions, no
  externs.
- tool_confine_path gains multi-root acceptance with the mode
  enforced at the call sites that differ by operation: read paths —
  read_file (tool.c) and list_dir (tool.c) — accept every
  root, write paths — the search_replace hunk parser (tool.c) and
  tool_patch_confined behind dispatch.c — accept read-write
  roots only. Workspace root first, then extras, memory exemption
  retired. The refusal error names every granted root with its mode
  so the model can see what it has — the message is the only
  guidance that survives compaction.
- contains_outside_path / normalize_scoped_path accept the extra
  roots: an absolute token inside any granted root passes, everything
  else still blocks. The filter is operation-blind by design (it
  cannot tell `cat` from a redirect); Landlock is the bound on what
  an executed tree actually does. But the layers bound different
  things, so the modes split: the file-tools confine bounds the
  model's tool calls (read-only roots refuse writes there — that is
  where transcript integrity is protected), while landlock bounds
  processes — and a re-exec'd child ai run is a trusted process that
  legitimately reads ~/.ai/config at startup and writes its own
  session under ~/.ai/projects. Landlock inheritance makes this
  load-bearing: restrictions persist across fork+exec and can never
  be widened by the child, so a scoped ai-supervisor launching
  supervised runs via its terminal hands every child its ruleset
  forever. landlock_apply therefore grants the built-ins differently
  from the file-tools layer: /tmp read-write (as it already does),
  ~/.ai read (config for spawned children), and ~/.ai/projects
  read-write (their session writes). An operator-granted read-write
  root (--add-dir / settings) is read-write at every layer; a
  read-only root is read-only at the file-tools layer and unchanged
  in landlock. jobs.c needs no change: it calls landlock_apply with
  its confine root, and the list rides inside.
- The block message (run.c) lists the granted roots the same way
  the refusal error does. The startup banner (ai.c) prints the
  extra roots with their modes so the grants are visible, matching
  the Workspace line's style. prompt.c needs no reword once /tmp
  is a default root — the bullet becomes honest as written.
  doc/config.md is rewritten for the settings.json layer and the
  permissions section; doc/workspace.md documents the defaults and
  the flag in its sandbox section; the repo-root doc/AI.md sketch is
  checked against what landed and corrected where it differs.

Residuals, deliberately left:

- Typed JSON values (numbers, booleans) for the environment-name keys
  are not built: the keys keep string semantics so every validation
  and precedence rule carries over unchanged. If types ever land,
  they land with their own validation pass.
- The lexical filter's `~` blind spot is documented, not fixed:
  contains_outside_path inspects only `/`-absolute and `..` tokens
  (run.c), so a `~/.ai/...` token passes unchecked and the
  shell expands it — under --full-access (no landlock) that is how
  $HOME is reachable today, an accident the named-root grants replace
  with an honest path. Whether ~-prefixed tokens join the check is a
  tightening decision with its own blast radius (HOME-relative paths
  are also the model's documented way to read job logs under
  /tmp/ai-jobs-$USER); recorded, not taken.
- Execution and device rights stay default-conservative: the
  built-in /tmp root keeps its scratch set (no exec, no device nodes —
  the reasoning at landlock.c stands), while an
  operator-granted root gets workspace-level rights including
  execution, exactly "matching workspace root permissions" as
  doc/AI.md now states — the /opt/shared shared-library use case
  needs it (ld.so maps libraries PROT_EXEC, so an extra root without
  exec rights breaks dynamic linking from it). Whether a settings
  entry can request read-only instead of read-write is a follow-up
  knob, not this round.
- A migration writer (converting an existing ~/.ai/config into
  settings.json automatically) is not built: the legacy reader keeps
  old files working, and a hand migration is one small file.

Implementation sketch:

- config.c: the settings.json parser — cJSON parse, top-level string
  keys into the existing config_entries store, permissions object
  into the new directory list, legacy ~/.ai/config read when the new
  file is absent, --init-config scaffold.
- cli.c: parse_add_dir_flag in the -C/-f pattern; cli accessor for
  the extra directories.
- The registered-roots module: registration function called from
  ai.c's startup after enter_workspace (the request_configure call
  site is the precedent), one query function each for the confine,
  the filter, and landlock; built-in defaults (/tmp read-write,
  ~/.ai/projects read-only) registered there.
- tool.c: tool_confine_path multi-root walk with modes, refusal error
  listing roots; memory exemption retired. run.c:
  contains_outside_path and normalize_scoped_path multi-root.
  landlock.c: one path rule per extra root with its mode.
- Banner line; doc/config.md, doc/workspace.md, doc/AI.md updates.
- Tests: settings.json parses (string keys, permissions list, tilde
  expansion) and a malformed file is a hard error; legacy config
  still reads; --add-dir appends; file tools reach a read-write root
  and read a read-only root but refuse writes there (error text
  asserted); a command naming an extra-root path passes validation
  while one outside all roots blocks; the banner lists the roots with
  modes; no -C, flag inert; --init-config scaffold round-trips.

Bookkeeping:

- This change is additive in every file it touches; TODO citations
  name file + symbol (never file:line), so insertions cannot stale
  them.
- The maintainer commits and publishes: do not commit, tag, or push,
  and do not run build.sh. Leave every change in the working tree.
  Set the brief's Status line to done with a summary when the suite
  is green.
