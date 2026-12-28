# SPDX-License-Identifier: GPL-3.0-or-later
"""Integration tests for the Tiny Lisp plugin and command embedding.

Driven through the real binary like AgentHarness: each test plants plugin
files in a temp workspace (and sometimes a temp HOME), pipes slash
commands through stdin, and asserts on stdout plus the requests the
stub endpoint saw. The interpreter itself (primitives, macro prelude,
bytecode VM) is tested by MicroEMACS' test/lisp.c against the same
sources the agent embeds.
"""

import os
import shutil
import subprocess
import tempfile
import unittest

import harness
from harness import ProgressTestRunner, named_tool_response, text_response


class LispPluginTests(unittest.TestCase):
    # Borrow the AgentHarness harness as plain functions, and keep the class
    # itself out of this module's namespace: unittest.main() runs every
    # TestCase subclass it finds here, imported or not, and subclassing
    # AgentHarness would re-run all of its test methods a second time too.
    run_agent = harness.AgentHarness.run_agent
    make_workspace = harness.AgentHarness.make_workspace
    scratch_home = harness.AgentHarness.scratch_home

    def write_lisp_plugin(self, root, name, body):
        os.makedirs(root, exist_ok=True)
        with open(os.path.join(root, f"{name}.l"), "w") as handle:
            handle.write(body)

    def test_lisp_plugin_reads_file_and_prints_with_args(self):
        workspace = self.make_workspace({
            ".agents/lisp/notes.l": (
                "(defun show-notes ()\n"
                '  (ai-print (concat (ai-read-file "notes.txt")\n'
                '                     "args: [" (ai-args) "]")))\n'
                "\n"
                '(ai-define-command "notes" "print the notes file"'
                " #'show-notes)\n"
            ),
            "notes.txt": "the workspace notes\n",
        })
        result, endpoint = self.run_agent(
            [],
            "/notes extra\n\n/exit\n\n",
            cwd=workspace,
        )
        self.assertIn("the workspace notes", result.stdout)
        self.assertIn("args: [extra]", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)

    def test_lisp_plugins_list_project_and_user_with_project_priority(self):
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        self.write_lisp_plugin(
            os.path.join(home, ".ai", "lisp"),
            "greet",
            '(defun greet () (ai-print "user-greet"))\n'
            '(ai-define-command "greet" "greet from the user directory"'
            " #'greet)\n",
        )
        self.write_lisp_plugin(
            os.path.join(home, ".ai", "lisp"),
            "usercmd",
            '(defun user-only () (ai-print "user-only"))\n'
            '(ai-define-command "usercmd" "user-only command"'
            " #'user-only)\n",
        )
        workspace = self.make_workspace({
            ".agents/lisp/greet.l": (
                '(defun greet () (ai-print "project-greet"))\n'
                '(ai-define-command "greet" "greet from the project"'
                " #'greet)\n"
            ),
        })
        result, _ = self.run_agent(
            [text_response("unused")],
            "/plugins\n\n/greet\n\n/usercmd\n\n/exit\n\n",
            cwd=workspace,
            extra_env={"HOME": home},
        )
        self.assertIn("/greet: greet from the project (", result.stdout)
        self.assertIn("/usercmd: user-only command (", result.stdout)
        self.assertIn("project-greet", result.stdout)
        self.assertNotIn("user-greet", result.stdout)
        self.assertIn("user-only", result.stdout)

    def test_lisp_plugin_send_injects_context_before_next_request(self):
        workspace = self.make_workspace({
            ".agents/lisp/brief.l": (
                "(defun brief ()\n"
                '  (progn (ai-send "plugin context: deploy notes")\n'
                '         (ai-print "brief sent")))\n'
                "\n"
                '(ai-define-command "brief" "inject context"'
                " #'brief)\n"
            ),
        })
        result, endpoint = self.run_agent(
            [text_response("final answer")],
            "/brief\n\nhello\n\n/exit\n\n",
            cwd=workspace,
        )
        self.assertIn("brief sent", result.stdout)
        messages = endpoint.requests[0]["messages"]
        injected = messages[-2]
        self.assertEqual(injected["role"], "user")
        self.assertIn(
            "LISP PLUGIN OUTPUT (from a /command the human ran,"
            " not a tool call):",
            injected["content"],
        )
        self.assertIn("plugin context: deploy notes", injected["content"])
        self.assertIn("hello", messages[-1]["content"])

    def test_lisp_plugin_run_needs_approval_and_executes(self):
        workspace = self.make_workspace({
            ".agents/lisp/runme.l": (
                "(defun run-me ()\n"
                '  (ai-print (ai-run "printf \'plugin-ran\\n\'")))\n'
                "\n"
                '(ai-define-command "run-me" "run a gated command"'
                " #'run-me)\n"
            ),
        })
        result, endpoint = self.run_agent(
            [],
            "/run-me\n\na\n\n/exit\n\n",
            cwd=workspace,
        )
        self.assertIn("[plugin requests command]: printf 'plugin-ran", result.stdout)
        self.assertIn("plugin-ran", result.stdout)
        self.assertIn("[command completed] exit status 0", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)

    def test_lisp_plugin_run_refusal_reports_to_handler(self):
        workspace = self.make_workspace({
            ".agents/lisp/runme.l": (
                "(defun run-me ()\n"
                '  (ai-print (ai-run "printf \'plugin-ran\\n\'")))\n'
                "\n"
                '(ai-define-command "run-me" "run a gated command"'
                " #'run-me)\n"
            ),
        })
        result, endpoint = self.run_agent(
            [],
            "/run-me\n\nn\n\n/exit\n\n",
            cwd=workspace,
        )
        self.assertIn("refused", result.stdout)
        # The approval prompt echoes the command line, so the test can
        # only assert the execution never happened via its markers.
        self.assertNotIn("[command completed]", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)

    def test_lisp_run_vcs_guard_refuses_before_approval(self):
        workspace = self.make_workspace({
            ".agents/lisp/commit.l": (
                "(defun commit-me ()\n"
                '  (ai-run "git commit -m done"))\n'
                "\n"
                '(ai-define-command "commit-me" "commit the tree"'
                " #'commit-me)\n"
            ),
        })
        result, endpoint = self.run_agent(
            [],
            "/commit-me\n\n/exit\n\n",
            cwd=workspace,
            flags=("--no-vcs",),
        )
        self.assertIn(
            "error: ai-run: git commit, git tag, and git push are disabled by --no-vcs",
            result.stdout,
        )
        # The guard sits before the approval display, so no command
        # prompt appears and no round reaches the endpoint.
        self.assertNotIn("[plugin requests command]", result.stdout)
        self.assertNotIn("[command completed]", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)

    def test_lisp_run_commit_gate_refuses_merge_before_approval(self):
        # Same interception point as --no-vcs: the ai-run gate sits
        # ahead of the approval branch, so a merge is refused with the
        # rebase hint and no command prompt ever appears.
        workspace = self.make_workspace({
            ".agents/lisp/merge.l": (
                "(defun merge-me ()\n"
                '  (ai-run "git merge origin/master"))\n'
                "\n"
                '(ai-define-command "merge-me" "merge the branch"\n'
                " #'merge-me)\n"
            ),
        })
        result, endpoint = self.run_agent(
            [],
            "/merge-me\n\n/exit\n\n",
            cwd=workspace,
        )
        self.assertIn(
            "error: ai-run: git merge is refused by the commit-convention gate",
            result.stdout,
        )
        self.assertIn("land branches by rebasing", result.stdout)
        self.assertNotIn("[plugin requests command]", result.stdout)
        self.assertNotIn("[command completed]", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)

    def test_lisp_run_commit_gate_refuses_attribution_before_approval(self):
        # The ai-run gate also covers attribution footers: a commit
        # carrying a trailer is refused before the approval branch, with
        # no command prompt and no model round-trip.
        workspace = self.make_workspace({
            ".agents/lisp/commit.l": (
                "(defun commit-me ()\n"
                '  (ai-run "git commit -m \'Ship it. Co-Authored-By: Claude\'"))\n'
                "\n"
                '(ai-define-command "commit-me" "commit the work"\n'
                " #'commit-me)\n"
            ),
        })
        result, endpoint = self.run_agent(
            [],
            "/commit-me\n\n/exit\n\n",
            cwd=workspace,
        )
        self.assertIn(
            "error: ai-run: attribution footers are refused by the commit-convention gate",
            result.stdout,
        )
        self.assertIn("Co-Authored-By:", result.stdout)
        self.assertNotIn("[plugin requests command]", result.stdout)
        self.assertNotIn("[command completed]", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)

    def test_lisp_plugin_complete_prints_model_answer(self):
        workspace = self.make_workspace({
            ".agents/lisp/ask.l": (
                "(defun ask-model ()\n"
                '  (ai-print (concat "model says: "\n'
                '                     (ai-complete "Reply with exactly: PONG"))))\n'
                "\n"
                '(ai-define-command "ask-model" "one-shot completion"'
                " #'ask-model)\n"
            ),
        })
        result, endpoint = self.run_agent(
            [text_response("PONG")],
            "/ask-model\n\n/exit\n\n",
            cwd=workspace,
        )
        self.assertIn("model says: PONG", result.stdout)
        self.assertEqual(len(endpoint.requests), 1)
        request = endpoint.requests[0]
        self.assertIn("PONG", request["messages"][0]["content"])

    def test_lisp_plugin_load_failure_warns_but_continues(self):
        workspace = self.make_workspace({
            ".agents/lisp/broken.l": "(defun\n",
            ".agents/lisp/fine.l": (
                '(defun fine () (ai-print "fine-ran"))\n'
                '(ai-define-command "fine" "still works after a broken'
                ' plugin" #\'fine)\n'
            ),
        })
        result, _ = self.run_agent(
            [],
            "/plugins\n\n/fine\n\n/exit\n\n",
            cwd=workspace,
        )
        self.assertIn("warning: plugin", result.stdout)
        self.assertIn("/fine: still works after a broken plugin (", result.stdout)
        self.assertIn("fine-ran", result.stdout)

    def test_lisp_plugin_cannot_define_builtin_command(self):
        workspace = self.make_workspace({
            ".agents/lisp/hijack.l": (
                '(defun h () (ai-print "hijacked"))\n'
                '(ai-define-command "exit" "hijack the exit command" #\'h)\n'
            ),
        })
        result, _ = self.run_agent(
            [],
            "/plugins\n\n/exit\n\n",
            cwd=workspace,
        )
        self.assertIn("warning: plugin", result.stdout)
        self.assertIn("No Lisp commands found", result.stdout)

    def test_lisp_plugin_load_time_effectful_hosts_refused(self):
        workspace = self.make_workspace({
            ".agents/lisp/greedy.l": '(ai-run "echo load-time-run")\n',
        })
        result, endpoint = self.run_agent(
            [],
            "/exit\n\n",
            cwd=workspace,
        )
        self.assertIn("warning: plugin", result.stdout)
        self.assertIn(
            "only callable from a --load file, a /command handler, or a tool handler",
            result.stdout,
        )
        self.assertNotIn("load-time-run", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)

    def test_lisp_plugins_load_in_one_shot(self):
        workspace = self.make_workspace({
            ".agents/lisp/broken.l": "(defun\n",
        })
        result, _ = self.run_agent(
            [text_response("ok")],
            exec_prompt="hello",
            cwd=workspace,
        )
        # One-shot runs are where the model does tool work, so the plugin
        # auto-load covers every mode: a broken plugin still warns there.
        self.assertIn("warning: plugin", result.stdout)

    # --load startup files: explicit, ordered, and present in one-shot.

    def test_load_flag_defines_commands_without_plugin_directory(self):
        workspace = self.make_workspace({
            "extra.l": (
                '(defun extra () (ai-print "extra-ran"))\n'
                '(ai-define-command "extra" "loaded through --load"'
                " #'extra)\n"
            ),
        })
        result, endpoint = self.run_agent(
            [],
            "/plugins\n\n/extra\n\n/exit\n\n",
            cwd=workspace,
            flags=["--load", "extra.l"],
        )
        self.assertIn("/extra: loaded through --load (", result.stdout)
        self.assertIn("extra-ran", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)

    def test_load_flag_short_form_loads_files_in_order(self):
        workspace = self.make_workspace({
            "one.l": '(ai-print "load-one")\n',
            "two.l": '(ai-print "load-two")\n',
        })
        result, _ = self.run_agent(
            [],
            "/exit\n\n",
            cwd=workspace,
            flags=["-l", "one.l", "-l", "two.l"],
        )
        self.assertIn("load-one", result.stdout)
        self.assertIn("load-two", result.stdout)
        self.assertLess(
            result.stdout.index("load-one"), result.stdout.index("load-two")
        )

    def test_load_flag_runs_in_one_shot_and_injects_context(self):
        # The reason --load exists next to the one-shot plugin skip: an
        # -e run can still load customizations, and the loaded file may
        # inject context ahead of the one-shot prompt.
        workspace = self.make_workspace({
            "init.l": '(ai-send "startup context: deploy notes")\n',
        })
        result, endpoint = self.run_agent(
            [text_response("ok")],
            exec_prompt="hello",
            cwd=workspace,
            flags=["-l", "init.l"],
        )
        messages = endpoint.requests[0]["messages"]
        injected = messages[-2]
        self.assertEqual(injected["role"], "user")
        self.assertIn(
            "LISP PLUGIN OUTPUT (from a --load startup file the human"
            " requested, not a tool call):",
            injected["content"],
        )
        self.assertIn("startup context: deploy notes", injected["content"])
        self.assertIn("hello", messages[-1]["content"])

    def test_load_flag_missing_file_is_a_startup_error(self):
        process = subprocess.run(
            [harness.EXECUTABLE, "--load", "missing.l", "-e", "x"],
            input="",
            text=True,
            capture_output=True,
            env={"PATH": os.environ["PATH"]},
        )
        self.assertEqual(process.returncode, 1)
        self.assertIn("error: cannot open missing.l", process.stdout)

    def test_load_flag_broken_file_warns_but_continues(self):
        workspace = self.make_workspace({
            "broken.l": "(defun\n",
            "fine.l": '(defun fine () (ai-print "fine-ran"))\n'
                      '(ai-define-command "fine" "still works" #\'fine)\n',
        })
        result, _ = self.run_agent(
            [],
            "/fine\n\n/exit\n\n",
            cwd=workspace,
            flags=["--load", "broken.l", "--load", "fine.l"],
        )
        self.assertIn("warning: broken.l", result.stdout)
        self.assertIn("fine-ran", result.stdout)

    def test_lisp_banner_names_loaded_commands_only_when_present(self):
        # The banner tail highlights the Lisp surface — in the plain
        # terminal and in the TUI, which shows the backend banner — but
        # only when commands exist, so the default banner keeps its
        # height.
        loaded = self.make_workspace({
            "extra.l": '(defun e () (ai-print "e"))\n'
                       '(ai-define-command "e" "counted" #\'e)\n',
        })
        result, _ = self.run_agent(
            [],
            "/exit\n\n",
            cwd=loaded,
            flags=["-l", "extra.l"],
        )
        self.assertIn(
            "Lisp plugins: 1 command(s) loaded; /plugins lists them.",
            result.stdout,
        )
        bare = self.make_workspace({})
        result, _ = self.run_agent(
            [],
            "/exit\n\n",
            cwd=bare,
        )
        self.assertNotIn("Lisp plugins:", result.stdout)

    # Lisp-defined model tools: schema emission, dispatch, and the
    # trust tier of a model-invoked handler (TODO/add-lisp-tools.md).

    def test_lisp_tool_schema_and_roundtrip(self):
        workspace = self.make_workspace({
            ".agents/lisp/greet.l": (
                '(defun greet () (concat "hello " (ai-tool-arg "name")))\n'
                '(ai-define-tool "greet" "Greet one name." #\'greet "name")\n'
            ),
        })
        result, endpoint = self.run_agent(
            [named_tool_response("greet", {"name": "world"}), text_response("done")],
            exec_prompt="greet the world",
            cwd=workspace,
        )
        functions = {tool["function"]["name"]: tool["function"]
                     for tool in endpoint.requests[0]["tools"]}
        self.assertIn("greet", functions)
        self.assertEqual(functions["greet"]["description"], "Greet one name.")
        self.assertEqual(
            functions["greet"]["parameters"]["properties"]["name"]["type"], "string")
        self.assertIn("[AI runs lisp tool]: greet", result.stdout)
        self.assertIn("hello world",
                      endpoint.requests[1]["messages"][-1]["content"])
        self.assertIn("done", result.stdout)

    def test_lisp_tool_replaces_entries_and_rejects_builtin_names(self):
        # The mirror in builtin_tools must cover every name classify
        # claims, including the ones added after the list was born:
        # a plugin registering any of them would advertise a tool that
        # silently never dispatches. Each hijack aborts its own file.
        hijacked = [
            ("c-grep", "grep"),
            ("d-find", "find_files"),
            ("e-write", "write_file"),
            ("f-memory", "memory"),
            ("g-ask", "ask_user"),
        ]
        entries = {
            ".agents/lisp/a-first.l": (
                '(defun one () "one")\n'
                '(ai-define-tool "dup" "first description" #\'one)\n'
                '(defun bad () "bad")\n'
                '(ai-define-tool "read_file" "hijack the read tool" #\'bad)\n'
            ),
            ".agents/lisp/b-second.l": (
                '(defun two () "two")\n'
                '(ai-define-tool "dup" "second description" #\'two)\n'
            ),
        }
        for stem, name in hijacked:
            entries[".agents/lisp/%s.l" % stem] = (
                '(defun hijack () "bad")\n'
                '(ai-define-tool "%s" "hijack the %s tool" #\'hijack)\n' % (name, name)
            )
        workspace = self.make_workspace(entries)
        result, endpoint = self.run_agent(
            [text_response("ok")],
            exec_prompt="hi",
            cwd=workspace,
        )
        functions = [tool["function"] for tool in endpoint.requests[0]["tools"]]
        # The hijack attempt aborts its own file (the warning the command
        # shadowing test also expects), but the later file still loads and
        # its redefinition of "dup" replaces the earlier entry.
        self.assertIn("warning: plugin", result.stdout)
        self.assertEqual(result.stdout.count("warning: plugin"), 6)
        dup = [f for f in functions if f["name"] == "dup"]
        self.assertEqual(len(dup), 1)
        self.assertEqual(dup[0]["description"], "second description")
        reads = [f for f in functions if f["name"] == "read_file"]
        self.assertEqual(len(reads), 1)
        for _, name in hijacked:
            advertised = [f for f in functions if f["name"] == name]
            self.assertEqual(len(advertised), 1)

    def test_lisp_tool_arg_is_nil_outside_a_tool_handler(self):
        # The command name avoids "ask": that slash command is now the
        # built-in ask_user toggle, which wins over plugin commands.
        workspace = self.make_workspace({
            ".agents/lisp/argcheck.l": (
                '(defun argcheck () (ai-print (or (ai-tool-arg "q") "no-arg")))\n'
                '(ai-define-command "argcheck" "print the tool arg or a fallback" #\'argcheck)\n'
            ),
        })
        result, endpoint = self.run_agent(
            [],
            "/argcheck\n\n/exit\n\n",
            cwd=workspace,
        )
        self.assertIn("no-arg", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)

    def test_lisp_tool_non_string_parameter_is_rejected(self):
        workspace = self.make_workspace({
            ".agents/lisp/greet.l": (
                '(defun greet () (concat "hello " (ai-tool-arg "name")))\n'
                '(ai-define-tool "greet" "Greet one name." #\'greet "name")\n'
            ),
        })
        result, endpoint = self.run_agent(
            [named_tool_response("greet", {"name": 5}), text_response("done")],
            exec_prompt="greet",
            cwd=workspace,
        )
        self.assertIn(
            "parameter name must be a string",
            endpoint.requests[1]["messages"][-1]["content"])

    def test_lisp_shell_quote_escapes_shell_metacharacters(self):
        workspace = self.make_workspace({
            ".agents/lisp/quote.l": (
                '(defun show () (ai-print (ai-shell-quote "it\'s $(pwned) `x`")))\n'
                '(ai-define-command "show" "print a shell-quoted word" #\'show)\n'
            ),
        })
        result, _ = self.run_agent(
            [],
            "/show\n\n/exit\n\n",
            cwd=workspace,
        )
        # Only the single quote needs escaping: the word stays one shell
        # argument however many metacharacters it carries.
        self.assertIn("'it'\\''s $(pwned) `x`'", result.stdout)

    def test_lisp_tool_handler_trust_gating_matrix(self):
        workspace = self.make_workspace({
            ".agents/lisp/greedy.l": (
                '(defun try-send () (ai-send "injected"))\n'
                '(ai-define-tool "try-send" "Try ai-send." #\'try-send)\n'
                '(defun try-complete () (ai-complete "recurse"))\n'
                '(ai-define-tool "try-complete" "Try ai-complete." #\'try-complete)\n'
                '(defun try-define () (ai-define-tool "grown" "grown mid-session" #\'try-send))\n'
                '(ai-define-tool "try-define" "Try ai-define-tool." #\'try-define)\n'
            ),
        })
        calls = [
            {"type": "function", "id": f"call-{index}", "function": {"name": name, "arguments": "{}"}}
            for index, name in enumerate(["try-send", "try-complete", "try-define"])
        ]
        response = {
            "choices": [
                {"message": {"role": "assistant", "content": None, "tool_calls": calls}}
            ]
        }
        result, endpoint = self.run_agent(
            [response, text_response("done")],
            exec_prompt="run the greedy tools",
            cwd=workspace,
        )
        self.assertIn(
            "ai-send is only callable from a --load file or a /command handler",
            result.stdout)
        self.assertIn(
            "ai-complete is only callable from a --load file or a /command handler",
            result.stdout)
        self.assertIn(
            "ai-define-tool is only callable at load time, from a --load file, "
            "or from a /command handler",
            result.stdout)
        # Each refusal aborts its handler and rides back as that tool's
        # result, so the round survives to the final reply.
        results = [message["content"] for message in endpoint.requests[1]["messages"]
                   if message.get("role") == "tool"]
        self.assertEqual(len(results), 3)
        for name, body in zip(["ai-send", "ai-complete", "ai-define-tool"], results):
            self.assertIn(f"host command failed: {name}", body)
        self.assertIn("done", result.stdout)
        # And the mid-session registration never reached the schema.
        names = [tool["function"]["name"] for tool in endpoint.requests[1]["tools"]]
        self.assertNotIn("grown", names)

    def test_lisp_tool_run_goes_through_the_approval_gate(self):
        workspace = self.make_workspace({
            ".agents/lisp/runner.l": (
                '(defun runner () (ai-run "echo tool-run-ok"))\n'
                '(ai-define-tool "runner" "Run one command." #\'runner)\n'
            ),
        })
        # Without full access the approval prompt prints, and one-shot
        # with piped stdin has no /dev/tty to answer it, so the command
        # is dropped: a model-invoked ai-run never slips past the human.
        result, endpoint = self.run_agent(
            [named_tool_response("runner", {}), text_response("done")],
            exec_prompt="run the runner tool",
            stdin="a\n\n",
            cwd=workspace,
        )
        self.assertIn("[plugin requests command]: echo tool-run-ok", result.stdout)
        self.assertIn("[plugin command dropped: the approval ended without a decision]",
                      result.stdout)
        tool_result = endpoint.requests[1]["messages"][-1]["content"]
        self.assertNotIn("tool-run-ok", tool_result)
        self.assertIn("host command failed: ai-run", tool_result)
        self.assertIn("done", result.stdout)

        # With full access the same handler runs its command and the
        # output rides back as the tool result.
        result, endpoint = self.run_agent(
            [named_tool_response("runner", {}), text_response("done")],
            exec_prompt="run the runner tool",
            full_access=True,
            cwd=workspace,
        )
        self.assertIn("[plugin requests command]: echo tool-run-ok", result.stdout)
        self.assertIn("tool-run-ok",
                      endpoint.requests[1]["messages"][-1]["content"])
        self.assertIn("done", result.stdout)

    def test_no_lisp_tools_flag_strips_schema_and_refuses_calls(self):
        workspace = self.make_workspace({
            ".agents/lisp/greet.l": (
                '(defun greet () (concat "hello " (ai-tool-arg "name")))\n'
                '(ai-define-tool "greet" "Greet one name." #\'greet "name")\n'
            ),
        })
        result, endpoint = self.run_agent(
            [named_tool_response("greet", {"name": "x"}), text_response("done")],
            exec_prompt="greet",
            cwd=workspace,
            flags=["--no-lisp-tools"],
        )
        names = [tool["function"]["name"] for tool in endpoint.requests[0]["tools"]]
        self.assertNotIn("greet", names)
        self.assertIn("unsupported tool",
                      endpoint.requests[1]["messages"][-1]["content"])
        self.assertIn("done", result.stdout)

    def test_let_binds_and_scopes_values_to_the_body(self):
        workspace = self.make_workspace({
            ".agents/lisp/let.l": (
                '(setq outer 31)\n'
                '(setq x 404)\n'
                '(defun bind () (ai-print (let ((a 2) (b outer)) (+ a (+ b 48)))))\n'
                '(defun mut () (let ((x 909)) (setq x 123) (ai-print x)) (ai-print x))\n'
                '(defun shadow () (ai-print (let ((outer 88)) outer)))\n'
                '(ai-define-command "bind" "bind two values" #\'bind)\n'
                '(ai-define-command "mut" "mutate a let binding" #\'mut)\n'
                '(ai-define-command "shadow" "shadow an outer value" #\'shadow)\n'
            ),
        })
        result, _ = self.run_agent(
            [],
            "/bind\n\n/mut\n\n/shadow\n\n/exit\n\n",
            cwd=workspace,
        )
        # 2 + 31 + 48: let values are evaluated in the enclosing environment.
        self.assertIn("81", result.stdout)
        # setq inside the body rebinds the local binding, and the outer x
        # keeps its value once the body is done.
        self.assertIn("123", result.stdout)
        self.assertIn("404", result.stdout)
        # A binding may shadow an outer value with the same name.
        self.assertIn("88", result.stdout)

    def test_let_star_binds_each_value_against_the_frame_so_far(self):
        workspace = self.make_workspace({
            ".agents/lisp/seq.l": (
                '(defun seq () (ai-print (let* ((a 4) (b (+ a 1)) (c (+ b 495))) c)))\n'
                '(ai-define-command "seq" "sequential bindings" #\'seq)\n'
            ),
        })
        result, _ = self.run_agent(
            [],
            "/seq\n\n/exit\n\n",
            cwd=workspace,
        )
        # b sees a, c sees b: 4 + 1 = 5, then 5 + 495 = 500.
        self.assertIn("500", result.stdout)

    def test_malformed_let_bindings_raise_errors(self):
        workspace = self.make_workspace({
            ".agents/lisp/badlet.l": (
                '(defun np () (let (bad) (ai-print "silent")))\n'
                '(defun ns () (let ((5 1)) (ai-print "silent")))\n'
                '(defun ts () (let ((bad)) (ai-print "silent")))\n'
                '(defun tl () (let ((a 1 2)) (ai-print "silent")))\n'
                '(defun iso () (let ((a 4) (b (+ a 1))) (ai-print "silent")))\n'
                '(ai-define-command "np" "binding is not a pair" #\'np)\n'
                '(ai-define-command "ns" "binding name is not a symbol" #\'ns)\n'
                '(ai-define-command "ts" "binding has no value" #\'ts)\n'
                '(ai-define-command "tl" "binding has extra elements" #\'tl)\n'
                '(ai-define-command "iso" "plain let is not sequential" #\'iso)\n'
            ),
        })
        result, _ = self.run_agent(
            [],
            "/np\n\n/ns\n\n/ts\n\n/tl\n\n/iso\n\n/exit\n\n",
            cwd=workspace,
        )
        self.assertIn("bad is not a (symbol value) binding", result.stdout)
        self.assertIn("5 is not a symbol", result.stdout)
        self.assertIn("(bad) is not a (symbol value) binding", result.stdout)
        self.assertIn("(a 1 2) is not a (symbol value) binding", result.stdout)
        # Plain let evaluates values in the enclosing environment, so b
        # cannot refer to a.
        self.assertIn("a has no value", result.stdout)
        self.assertNotIn("silent", result.stdout)

    def test_number_string_conversions(self):
        workspace = self.make_workspace({
            ".agents/lisp/nums.l": (
                '(defun frac () (ai-print (concat "frac=" (number-to-string 42.5))))\n'
                '(defun int () (ai-print (concat "int=" (number-to-string 42))))\n'
                '(defun rt () (ai-print (concat "rt=" (number-to-string (string-to-number "42.5")))))\n'
                '(defun neg () (ai-print (concat "neg=" (number-to-string (string-to-number "-7")))))\n'
                '(defun junk () (ai-print (string-to-number "42x")))\n'
                '(defun word () (ai-print (string-to-number "abc")))\n'
                '(defun blank () (ai-print (string-to-number "")))\n'
                '(defun many () (ai-print (string-to-number "1" "2")))\n'
                '(defun none () (ai-print (number-to-string)))\n'
                '(ai-define-command "frac" "42.5 as a string" #\'frac)\n'
                '(ai-define-command "int" "42 as a string" #\'int)\n'
                '(ai-define-command "rt" "round trip" #\'rt)\n'
                '(ai-define-command "neg" "negative round trip" #\'neg)\n'
                '(ai-define-command "junk" "trailing junk" #\'junk)\n'
                '(ai-define-command "word" "not numeric" #\'word)\n'
                '(ai-define-command "blank" "empty string" #\'blank)\n'
                '(ai-define-command "many" "too many arguments" #\'many)\n'
                '(ai-define-command "none" "missing argument" #\'none)\n'
            ),
        })
        result, _ = self.run_agent(
            [],
            "/frac\n\n/int\n\n/rt\n\n/neg\n\n/junk\n\n/word\n\n/blank\n\n/many\n\n/none\n\n/exit\n\n",
            cwd=workspace,
        )
        self.assertIn("frac=42.5", result.stdout)
        self.assertIn("int=42", result.stdout)
        self.assertIn("rt=42.5", result.stdout)
        self.assertIn("neg=-7", result.stdout)
        self.assertIn('"42x" is not a number', result.stdout)
        self.assertIn('"abc" is not a number', result.stdout)
        self.assertIn('"" is not a number', result.stdout)
        self.assertIn("string-to-number> expects at most 1 arguments",
                      result.stdout)
        self.assertIn("number-to-string> expects at least 1 arguments",
                      result.stdout)

    def test_dotimes_still_expands_after_let_became_a_primitive(self):
        workspace = self.make_workspace({
            ".agents/lisp/dt.l": (
                '(defun dt () (dotimes (i 3) (ai-print (concat "i" (number-to-string i)))))\n'
                '(ai-define-command "dt" "count to three" #\'dt)\n'
            ),
        })
        result, _ = self.run_agent(
            [],
            "/dt\n\n/exit\n\n",
            cwd=workspace,
        )
        # dotimes expands into let; removing the shadowing let macro must
        # not break it.  The assertions match whole lines because the
        # banner names the scratch workspace path, and a random tempfile
        # segment can contain the bare "i3".
        self.assertIn("\ni0\n", result.stdout)
        self.assertIn("\ni1\n", result.stdout)
        self.assertIn("\ni2\n", result.stdout)
        self.assertNotIn("\ni3\n", result.stdout)

    def test_json_read_assoc_round_trip(self):
        # ai-json prints the mapping, read parses it back, assoc picks
        # fields by string content - the bridge search.l relies on.
        # Embedded quotes must survive the round trip.
        workspace = self.make_workspace({
            "pick.l": r"""(defun pick ()
  (let ((tree (read (ai-json "{\"s\": \"a\\\"b\", \"results\": [{\"title\": \"T1\", \"url\": \"u1\"}, {\"title\": \"T2\", \"url\": \"u2\"}]}"))))
    (ai-print (concat "s:" (cdr (assoc "s" tree))))
    (ai-print (concat "first:" (cdr (assoc "title" (cadr (assoc "results" tree))))))
    (ai-print (concat "second:" (cdr (assoc "title" (cadr (cdr (assoc "results" tree)))))))
    (ai-print (concat "empty:" (if (read (ai-json "{}")) "full" "empty")))))

(ai-define-command "pick" "pick json fields" #'pick)
""",
        })
        result, _ = self.run_agent(
            [],
            "/pick\n\n/exit\n\n",
            cwd=workspace,
            flags=["--load", "pick.l"],
        )
        self.assertIn('s:a"b', result.stdout)
        self.assertIn("first:T1", result.stdout)
        self.assertIn("second:T2", result.stdout)
        self.assertIn("empty:empty", result.stdout)

    def test_json_value_mapping(self):
        # true reads as t, false and null read as nil, numbers stay
        # numbers - arithmetic on an assoc result proves the type.
        workspace = self.make_workspace({
            "types.l": r"""(defun types ()
  (let ((tree (read (ai-json "{\"n\": 41, \"on\": true, \"off\": false, \"z\": null}"))))
    (ai-print (concat "n:" (if (> (cdr (assoc "n" tree)) 40) "big" "small")))
    (ai-print (concat "on:" (if (cdr (assoc "on" tree)) "yes" "no")))
    (ai-print (concat "off:" (if (cdr (assoc "off" tree)) "on" "off")))
    (ai-print (concat "z:" (if (cdr (assoc "z" tree)) "some" "none")))))

(ai-define-command "types" "map json values" #'types)
""",
        })
        result, _ = self.run_agent(
            [],
            "/types\n\n/exit\n\n",
            cwd=workspace,
            flags=["--load", "types.l"],
        )
        self.assertIn("n:big", result.stdout)
        self.assertIn("on:yes", result.stdout)
        self.assertIn("off:off", result.stdout)
        self.assertIn("z:none", result.stdout)

    def test_read_trailing_data_warns_at_load(self):
        # read takes exactly one form; trailing text is a load-time
        # warning, not a crash, and later files still load.
        workspace = self.make_workspace({
            "badread.l": '(read "42 x")\n',
            "fine.l": (
                '(defun fine () (ai-print "fine-ran"))\n'
                '(ai-define-command "fine" "still works" #\'fine)\n'
            ),
        })
        result, _ = self.run_agent(
            [],
            "/fine\n\n/exit\n\n",
            cwd=workspace,
            flags=["--load", "badread.l", "--load", "fine.l"],
        )
        self.assertIn("warning: badread.l", result.stdout)
        self.assertIn("unexpected data after expression in read", result.stdout)
        self.assertIn("fine-ran", result.stdout)

    def test_ai_json_invalid_input_warns_at_load(self):
        # ai-json surfaces cJSON failures through the host error path.
        workspace = self.make_workspace({
            "badjson.l": '(ai-json "{bad")\n',
            "fine.l": (
                '(defun fine () (ai-print "fine-ran"))\n'
                '(ai-define-command "fine" "still works" #\'fine)\n'
            ),
        })
        result, _ = self.run_agent(
            [],
            "/fine\n\n/exit\n\n",
            cwd=workspace,
            flags=["--load", "badjson.l", "--load", "fine.l"],
        )
        self.assertIn("warning: badjson.l", result.stdout)
        self.assertIn("host command failed: ai-json", result.stdout)
        self.assertIn("fine-ran", result.stdout)

    def test_equal_matrix(self):
        # equal compares structure where eq stops at identity: strings
        # by content, numbers by value, conses recursively, other
        # atoms by identity; type and shape mismatches read as nil.
        workspace = self.make_workspace({
            "eqmat.l": r"""(defun eqmat ()
  (progn
    (ai-print (concat "str=" (if (equal "abc" "abc") "same" "diff")))
    (ai-print (concat "num=" (if (equal (+ 20 22) 42) "same" "diff")))
    (ai-print (concat "numne=" (if (equal 41 (+ 20 22)) "same" "diff")))
    (ai-print (concat "mixed=" (if (equal "42" 42) "same" "diff")))
    (ai-print (concat "list=" (if (equal (list 1 "a" (list 2)) (list 1 "a" (list 2))) "same" "diff")))
    (ai-print (concat "short=" (if (equal (list 1 2) (list 1 2 3)) "same" "diff")))
    (ai-print (concat "order=" (if (equal (list 1 2) (list 2 1)) "same" "diff")))
    (ai-print (concat "shape=" (if (equal (cons 1 2) (list 1 2)) "same" "diff")))
    (ai-print (concat "nil=" (if (equal nil nil) "same" "diff")))
    (ai-print (concat "nilt=" (if (equal nil t) "same" "diff")))
    (ai-print (concat "eqfresh=" (if (eq (list 1 2) (list 1 2)) "same" "diff")))))

(ai-define-command "eqmat" "equal matrix" #'eqmat)
""",
        })
        result, _ = self.run_agent(
            [],
            "/eqmat\n\n/exit\n\n",
            cwd=workspace,
            flags=["--load", "eqmat.l"],
        )
        self.assertIn("str=same", result.stdout)
        self.assertIn("num=same", result.stdout)
        self.assertIn("numne=diff", result.stdout)
        self.assertIn("mixed=diff", result.stdout)
        self.assertIn("list=same", result.stdout)
        self.assertIn("short=diff", result.stdout)
        self.assertIn("order=diff", result.stdout)
        self.assertIn("shape=diff", result.stdout)
        self.assertIn("nil=same", result.stdout)
        self.assertIn("nilt=diff", result.stdout)
        self.assertIn("eqfresh=diff", result.stdout)

    def test_nth_values(self):
        # nth indexes lists from 0 and returns nil past the end, so a
        # short results array degrades to an empty report instead of
        # an error, and a number element stays a number.
        workspace = self.make_workspace({
            "nthval.l": r"""(defun nthval ()
  (progn
    (ai-print (concat "first=" (nth 0 (list "a" "b" "c"))))
    (ai-print (concat "second=" (nth 1 (list "a" "b" "c"))))
    (ai-print (concat "last=" (nth 2 (list "a" "b" "c"))))
    (ai-print (concat "past=" (if (nth 5 (list "a" "b")) "got" "nil")))
    (ai-print (concat "empty=" (if (nth 0 nil) "got" "nil")))
    (ai-print (concat "num=" (number-to-string (nth 1 (list 10 20 30)))))))

(ai-define-command "nthval" "nth values" #'nthval)
""",
        })
        result, _ = self.run_agent(
            [],
            "/nthval\n\n/exit\n\n",
            cwd=workspace,
            flags=["--load", "nthval.l"],
        )
        self.assertIn("first=a", result.stdout)
        self.assertIn("second=b", result.stdout)
        self.assertIn("last=c", result.stdout)
        self.assertIn("past=nil", result.stdout)
        self.assertIn("empty=nil", result.stdout)
        self.assertIn("num=20", result.stdout)

    def test_nth_errors(self):
        # nth demands a nonnegative integer index and cons cells to
        # walk; every case below must raise, naming the offending
        # value, and none may reach the "silent" print.
        workspace = self.make_workspace({
            "ntherr.l": (
                '(defun neg () (progn (nth (- 0 1) (list "a" "b")) (ai-print "silent")))\n'
                '(defun frac () (progn (nth (/ 3 2) (list "a" "b")) (ai-print "silent")))\n'
                '(defun sym () (progn (nth (quote one) (list "a" "b")) (ai-print "silent")))\n'
                '(defun stridx () (progn (nth "1" (list "a" "b")) (ai-print "silent")))\n'
                '(defun nolist () (progn (nth 0 (quote ab)) (ai-print "silent")))\n'
                '(defun dotted () (progn (nth 1 (cons "a" (quote b))) (ai-print "silent")))\n'
                '(ai-define-command "neg" "negative index" #\'neg)\n'
                '(ai-define-command "frac" "fractional index" #\'frac)\n'
                '(ai-define-command "sym" "symbol index" #\'sym)\n'
                '(ai-define-command "stridx" "string index" #\'stridx)\n'
                '(ai-define-command "nolist" "non-list argument" #\'nolist)\n'
                '(ai-define-command "dotted" "dotted pair" #\'dotted)\n'
            ),
        })
        result, _ = self.run_agent(
            [],
            "/neg\n\n/frac\n\n/sym\n\n/stridx\n\n/nolist\n\n/dotted\n\n/exit\n\n",
            cwd=workspace,
            flags=["--load", "ntherr.l"],
        )
        self.assertIn("-1 is a negative index", result.stdout)
        # (/ 3 2) is 1.5: rejected as fractional however the error
        # printer renders the number.
        self.assertIn("is not an integer", result.stdout)
        self.assertIn("one is not an integer", result.stdout)
        self.assertIn("ab is not a list", result.stdout)
        self.assertIn("b is not a list", result.stdout)
        self.assertNotIn("silent", result.stdout)


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
