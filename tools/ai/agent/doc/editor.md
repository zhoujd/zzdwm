# The Standalone Editor

The standalone multiline editor behind the agent's input.

Run the same multiline editor standalone with:

```sh
tools/ai/agent/ai editor
```

Enter prints the edited text to standard output and exits with status 0;
`C-C`, `C-D` on an empty input, or EOF cancels with status 130, so it can
back shell prompts and capture scripts. An `ai-editor` symlink works too.

Press `PageUp`/`PageDown` to scroll the conversation history.
