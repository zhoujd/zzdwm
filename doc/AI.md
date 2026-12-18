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
granted **read-write** access across file tools, matching workspace root
permissions.

### Configuration (`settings.json`)

```json
{
  "permissions": {
    "additionalDirectories": [
      "/tmp",
      "~/.ai"
    ]
  }
}
```

### CLI Flag (`--add-dir`)

```sh
ai --add-dir /opt/shared --add-dir ../shared-lib
```

> **Note:** Read-only access exists only for built-in defaults
> (`~/.ai/projects`); all user-configured entries are read-write, and a
> per-entry mode knob (`ro`/`rw`) is deferred as a future enhancement.
