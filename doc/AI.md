# AI

## Clause Tips

To close or exit the interactive /diff panel view in Claude Code
(which displays the "source: Current" vs turn-by-turn source selectors),
you can use the following methods:
• Press Esc: Pressing the Escape key on your keyboard will instantly close
  the diff overlay interface and return you to the main chat.
• Run /diff again: Typing and submitting /diff a second time acts as a
  toggle to turn the view off.
• Press Enter: If you have selected a specific file or view from the panel,
  Enter can drill into or toggle out of the view depending on your
  selection context.

## AI agent (tools/ai/agent)

```sh
$ ai --full-access -e "run make -C tools/ai/agent test and report the result only; \
    do not build, rebuild, clean, or commit anything while it runs" \
    > /tmp/ai-suite-run.log 2>&1

$ ai -C ~/zzdwm -S undo-p2 --full-access --no-vcs --no-ask -e \
    "$(cat /tmp/undo-p2-task.md)" > /tmp/undo-p2-run.log 2>&1 < /dev/null
```

## To add access to extra directories outside the workspace

By default, two built-in directories are pre-configured outside the workspace:

- `/tmp` — **read-write** (`read_file`, `list_dir`, `search_replace`)
- `~/.ai/projects` — **read-only** (`read_file`, `list_dir` only; rejected by
  `search_replace`)

Additional paths configured via `additionalDirectories` or `--add-dir` are
granted **read-write** access across every layer — file tools, command
validation, and Landlock — matching workspace root permissions, execution
included. Each path is realpath'd at startup the way `-C` is, against the
launch directory, and an unresolvable path is a startup error. The grants
apply under `-C`; without a workspace scope they are accepted and inert.
The startup banner lists every granted root with its mode whenever an
operator grant joins the built-ins; a default run keeps the banner's
height (the TUI shows only the banner's tail).

### Configuration (`~/.ai/settings.json`)

```json
{
  "env": {
    "AI_API_URL": "http://10.0.0.5:8090/v1/chat/completions",
    "AI_MODEL": "glm-5.3"
  },
  "permissions": {
    "additionalDirectories": [
      "/opt/shared",
      "~/scratch"
    ]
  }
}
```

`~` alone or an `~/` prefix expands against `$HOME`. The ten environment
keys live inside the file's `env` object; the full shape is in
`tools/ai/agent/doc/config.md`.

### CLI Flag (`--add-dir`)

```sh
ai -C ~/proj --add-dir /opt/shared --add-dir ../shared-lib
```

Both entry points accept the flag: `ai tui -C ~/proj --add-dir /opt/shared`
forwards its grants to the backend session the interface launches.

> **Note:** Read-only access exists only for built-in defaults
> (`~/.ai/projects`); all user-configured entries are read-write, and a
> per-entry mode knob (`ro`/`rw`) is deferred as a future enhancement.
