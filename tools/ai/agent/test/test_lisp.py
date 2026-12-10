"""Integration tests for the Tiny Lisp plugin and command embedding.

Driven through the real binary like AgentTests: each test plants plugin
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

import test_agent
from test_agent import ProgressTestRunner, named_tool_response, text_response


class LispPluginTests(unittest.TestCase):
    # Borrow the AgentTests harness as plain functions, and keep the class
    # itself out of this module's namespace: unittest.main() runs every
    # TestCase subclass it finds here, imported or not, and subclassing
    # AgentTests would re-run all of its test methods a second time too.
    run_agent = test_agent.AgentTests.run_agent
    make_workspace = test_agent.AgentTests.make_workspace
    scratch_home = test_agent.AgentTests.scratch_home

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

    def test_lisp_plugin_complete_prints_model_answer(self):
        workspace = self.make_workspace({
            ".agents/lisp/ask.l": (
                "(defun ask-model ()\n"
                '  (ai-print (concat "model says: "\n'
                '                     (ai-complete "Reply with exactly: PONG"))))\n'
                "\n"
                '(ai-define-command "ask" "one-shot completion"'
                " #'ask-model)\n"
            ),
        })
        result, endpoint = self.run_agent(
            [text_response("PONG")],
            "/ask\n\n/exit\n\n",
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
            [test_agent.EXECUTABLE, "--load", "missing.l", "-e", "x"],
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
        workspace = self.make_workspace({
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
        })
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
        dup = [f for f in functions if f["name"] == "dup"]
        self.assertEqual(len(dup), 1)
        self.assertEqual(dup[0]["description"], "second description")
        reads = [f for f in functions if f["name"] == "read_file"]
        self.assertEqual(len(reads), 1)

    def test_lisp_tool_arg_is_nil_outside_a_tool_handler(self):
        workspace = self.make_workspace({
            ".agents/lisp/ask.l": (
                '(defun ask () (ai-print (or (ai-tool-arg "q") "no-arg")))\n'
                '(ai-define-command "ask" "print the tool arg or a fallback" #\'ask)\n'
            ),
        })
        result, endpoint = self.run_agent(
            [],
            "/ask\n\n/exit\n\n",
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


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
