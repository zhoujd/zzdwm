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

```
$ ai --full-access -e "run make -C tools/ai/agent test and report the result only; \
    do not build, rebuild, clean, or commit anything while it runs" \
    > /tmp/ai-suite-run.log 2>&1

$ ai -C ~/zzdwm -S undo-p2 --full-access --no-vcs --no-ask -e \
    "$(cat /tmp/undo-p2-task.md)" > /tmp/undo-p2-run.log 2>&1 < /dev/null
```

## To add access to extra directories outside the workspace

### Configuration (settings.json)

```
{
  "permissions": {
    "additionalDirectories": [
      "/tmp",
      "~/.ai"
    ]
  }
}
```

### CLI Flag (--add-dir)
```
ai --add-dir /tmp --add-dir ../shared-lib
```
