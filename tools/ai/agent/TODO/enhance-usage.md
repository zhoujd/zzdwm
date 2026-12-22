# Shared Help Helper in C

- Since ai and ai tui share 17 identical options and the Environment: block,
centralizing print_common_options() and print_env_help() in binary avoids
drift and saves a few hundred bytes of static string data.

- Use grouped layout that preserves every flag, argument, and description
while making it readable in a terminal

- Combine both into a single deduplicated C source snippet
(print_cli_help / print_tui_help)


```
Usage: ai [options] [prompt]

Workspace & Permissions:
-C, --cwd <dir>         Set the workspace directory
--add-dir <dir>         Grant read-write access outside -C (up to 8)
--full-access           Run commands without approval
--no-shell              File tools and task_state only; no terminal or job tools
--no-vcs                Block git commit, git tag, and git push
--no-lisp-tools         Strip plugin-defined tools from the model's tool list
--no-ask                Remove ask_user tool; model never asks questions

Session & Context:
-S, --session <name>    Save under ~/.ai/projects/<workspace>/<name>.jsonl
--continue              Resume the newest saved session, or -S <name>'s
--resume <file>         Resume a specific session file
-f <file>               Attach a text file (up to 8 times)
-l, --load <file>       Evaluate a Lisp file at startup (up to 8, in order)

Model & Execution:
-m, --model <name>      Override AI_MODEL for this run
--think <level>         Override AI_THINKING (off, low, high, max)
-t, --timeout <sec>     Per-command timeout; 0 is unlimited
-e, -exec <prompt>      Run one non-empty one-shot prompt
--btw <question>        Ask the model one side question and exit
--quiet                 Fold AI command output on screen (same as /quiet)
--ui                    Use the line-oriented UI protocol

Maintenance & Info:
--init-config           Write a ~/.ai/settings.json template and exit
--clean                 Remove stored job logs and exit
--list                  List saved sessions, newest first, and exit
--prune <days>          Remove saved sessions older than <days> (e.g. 30d) and exit
--help                  Show this help
--version               Show version information
```
