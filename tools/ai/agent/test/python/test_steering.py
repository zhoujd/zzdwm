# SPDX-License-Identifier: GPL-3.0-or-later
import fcntl
import json
import os
import pty
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
import unittest

from harness import (
    AgentHarness, EXECUTABLE, read_until, register_pty_cleanup,
    register_reap_cleanup, tool_response, named_tool_response,
    text_response, ProgressTestRunner, Endpoint, SlowResponse
)

class SteeringTests(AgentHarness):

    def test_allow_executes_and_continues(self):
        result, endpoint = self.run_agent(
            [tool_response("printf 'hello\\n'"), text_response("final answer")],
            "diagnose\n\na\n\n\n/exit\n\n",
        )
        self.assertIn("hello", result.stdout)
        self.assertIn("final answer", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)

    def test_trust_answer_approves_matching_commands_for_the_session(self):
        result, endpoint = self.run_agent(
            [
                tool_response("printf 'first\\n'"),
                tool_response("printf 'second\\n'"),
                text_response("done"),
            ],
            "diagnose\n\nt\n/exit\n\n",
        )
        self.assertIn("[trust] printf for this session", result.stdout)
        self.assertIn("[trusted] printf 'second\\n'", result.stdout)
        self.assertIn("first", result.stdout)
        self.assertIn("second", result.stdout)
        self.assertEqual(result.stdout.count("[a]llow"), 1)
        self.assertEqual(len(endpoint.requests), 3)

    def test_trusted_word_does_not_cover_compound_commands(self):
        result, endpoint = self.run_agent(
            [
                tool_response("printf 'first\\n'"),
                tool_response("printf 'second\\n'; printf 'third\\n'"),
                text_response("done"),
            ],
            "diagnose\n\nt\nn\n/exit\n\n",
        )
        self.assertIn("[trust] printf for this session", result.stdout)
        self.assertIn("first", result.stdout)
        self.assertEqual(result.stdout.count("[a]llow"), 2)
        self.assertEqual(len(endpoint.requests), 3)

    def test_untrust_clears_trusted_words(self):
        result, endpoint = self.run_agent(
            [
                tool_response("printf 'first\\n'"),
                tool_response("printf 'second\\n'"),
                text_response("done"),
            ],
            "diagnose\n\nt\n/untrust\n\n/exit\n\n",
        )
        self.assertIn("[trust] printf for this session", result.stdout)
        self.assertIn("[trusted] printf 'second\\n'", result.stdout)
        self.assertIn("[trust] list cleared; commands prompt for approval again", result.stdout)
        self.assertIn("second", result.stdout)
        self.assertEqual(len(endpoint.requests), 3)

    def test_untrust_without_trusted_words_reports_empty_list(self):
        result, endpoint = self.run_agent(
            [text_response("unused")],
            "/untrust\n\n/exit\n\n",
        )
        self.assertIn("[trust] nothing is trusted this session", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)

    def test_piped_one_shot_never_reads_approval_from_stdin(self):
        endpoint = Endpoint([tool_response("printf 'must-not-run\\n'"), text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        process = subprocess.Popen(
            [EXECUTABLE, "-exec", "diagnose"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            # The refusal under test only fires when /dev/tty cannot be
            # opened. Inherit the runner's controlling terminal and the
            # approval prompt would block on a human there instead; a
            # fresh session leaves the child without one either way.
            start_new_session=True,
            env={
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            },
        )
        register_reap_cleanup(self, process)
        process.stdin.write(b"approval collision\n")
        process.stdin.flush()
        output, _ = process.communicate(timeout=10)
        self.assertEqual(process.returncode, 1)
        self.assertIn(b"command approval needs /dev/tty", output)
        self.assertNotIn(b"Command output:", output)
        self.assertEqual(len(endpoint.requests), 1)

    def test_file_command_attaches_to_the_next_prompt(self):
        with tempfile.TemporaryDirectory() as workspace:
            source = os.path.join(workspace, "source.txt")
            with open(source, "w", encoding="utf-8") as handle:
                handle.write("attached <value>")
            result, endpoint = self.run_agent(
                [text_response("done")],
                "/file source.txt\n\ndiagnose\n\n/exit\n\n",
                cwd=workspace,
            )
        self.assertIn("[file] source.txt attached to the next prompt", result.stdout)
        content = endpoint.requests[0]["messages"][-1]["content"]
        self.assertIn(
            '<file path="source.txt">\nattached &lt;value&gt;\n</file>', content
        )
        self.assertTrue(content.endswith("diagnose"))

    def test_at_shorthand_attaches_like_file_command(self):
        with tempfile.TemporaryDirectory() as workspace:
            source = os.path.join(workspace, "source.txt")
            with open(source, "w", encoding="utf-8") as handle:
                handle.write("attached <value>")
            result, endpoint = self.run_agent(
                [text_response("done")],
                "@ source.txt\n\ndiagnose\n\n/exit\n\n",
                cwd=workspace,
            )
        self.assertIn("[file] source.txt attached to the next prompt", result.stdout)
        content = endpoint.requests[0]["messages"][-1]["content"]
        self.assertIn(
            '<file path="source.txt">\nattached &lt;value&gt;\n</file>', content
        )
        self.assertTrue(content.endswith("diagnose"))

    def test_file_command_reports_missing_file(self):
        result, endpoint = self.run_agent(
            [text_response("done")],
            "/file missing.txt\n\ndiagnose\n\n/exit\n\n",
        )
        self.assertIn("error: cannot open missing.txt", result.stdout)
        content = endpoint.requests[0]["messages"][-1]["content"]
        self.assertNotIn("<file path=", content)
        self.assertTrue(content.endswith("diagnose"))

    def test_file_command_usage_hint_without_path(self):
        result, endpoint = self.run_agent(
            [text_response("done")],
            "/file\n\n@\n\ndiagnose\n\n/exit\n\n",
        )
        self.assertEqual(result.stdout.count("usage: /file <path> or @ <path>"), 2)
        content = endpoint.requests[0]["messages"][-1]["content"]
        self.assertNotIn("<file path=", content)
        self.assertTrue(content.endswith("diagnose"))

    def test_file_command_expands_tilde(self):
        # The REPL line never passes through a shell, so a leading ~ must
        # be expanded here instead of reaching fopen verbatim.
        with tempfile.TemporaryDirectory() as workspace:
            source = os.path.join(workspace, "source.txt")
            with open(source, "w", encoding="utf-8") as handle:
                handle.write("attached <value>")
            result, endpoint = self.run_agent(
                [text_response("done")],
                "@ ~/source.txt\n\ndiagnose\n\n/exit\n\n",
                cwd=workspace,
                extra_env={"HOME": workspace},
            )
        self.assertIn(
            f"[file] {workspace}/source.txt attached to the next prompt",
            result.stdout,
        )
        content = endpoint.requests[0]["messages"][-1]["content"]
        self.assertIn(
            f'<file path="{workspace}/source.txt">\nattached &lt;value&gt;\n</file>',
            content,
        )
        self.assertTrue(content.endswith("diagnose"))

    def test_edit_command_before_execution(self):
        result, endpoint = self.run_agent(
            [tool_response("printf 'original\\n'"), text_response("done")],
            "diagnose\n\ne\nprintf 'edited\\n'\n\n\n/exit\n\n",
        )
        self.assertIn("edited", result.stdout)
        self.assertNotIn("Command output:\noriginal", result.stdout)
        self.assertIn("edited", endpoint.requests[1]["messages"][-1]["content"])

    def test_refuse_and_steer_without_execution(self):
        result, endpoint = self.run_agent(
            [tool_response("printf 'not-run\\n'"), text_response("changed")],
            "diagnose\n\ns\nuse journalctl instead\n\n\n/exit\n\n",
        )
        self.assertNotIn("Command output:\nnot-run", result.stdout)
        self.assertIn("changed", result.stdout)
        messages = endpoint.requests[1]["messages"]
        self.assertIn("Execution skipped", messages[-2]["content"])
        self.assertIn("HUMAN STEERING DURING TOOL EXECUTION", messages[-1]["content"])

    def test_multiline_steer_preserves_newlines(self):
        result, endpoint = self.run_agent(
            [tool_response("printf 'not-run\n'"), text_response("changed")],
            "diagnose\n\ns\nfirst line\nsecond line\n\n\n/exit\n\n",
        )
        self.assertNotIn("Command output:\nnot-run", result.stdout)
        messages = endpoint.requests[1]["messages"]
        self.assertIn(
            "HUMAN STEERING DURING TOOL EXECUTION: first line\nsecond line",
            messages[-1]["content"],
        )

    def test_full_access_runs_and_accepts_live_steering(self):
        result, endpoint = self.run_agent_later(
            [tool_response("printf 'auto\\n'"), text_response("done")],
            "stop here\n\n",
            "/exit\n\n",
            full_access=True,
            api_timeout="5",
            delay=1.5,
            live_delay=1.0,
            wait=4.5,
        )
        self.assertIn("auto", result)
        self.assertIn(
            "HUMAN STEERING DURING TOOL EXECUTION: stop here",
            endpoint.requests[1]["messages"][-1]["content"],
        )

    def test_runtime_force_toggle_allows_then_requires_approval(self):
        result, endpoint = self.run_agent(
            [
                tool_response("printf 'forced\\n'"),
                text_response("done"),
                tool_response("printf 'not-run\\n'"),
                text_response("done"),
            ],
            "/force\n\ndiagnose\n\n\n\n/force\n\ndiagnose\n\nn\n\n/exit\n\n",
        )
        self.assertIn("forced", result.stdout)
        self.assertIn("not-run", result.stdout)
        refused_messages = [
            message["content"] for message in endpoint.requests[2]["messages"]
            if message["role"] == "tool"
        ]
        refused_messages += [
            message["content"] for message in endpoint.requests[3]["messages"]
            if message["role"] == "tool"
        ]
        self.assertTrue(
            any("Execution refused by the human" in content for content in refused_messages)
        )
        self.assertEqual(len(endpoint.requests), 4)

    def test_live_steering_during_command(self):
        result, endpoint = self.run_agent_later(
            [tool_response("sleep 1"), text_response("done")],
            "stop after this output\n",
            "\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
            wait=1.8,
        )
        self.assertIn("live steering queued", result)
        messages = endpoint.requests[1]["messages"]
        self.assertIn(
            "HUMAN STEERING DURING TOOL EXECUTION: stop after this output",
            messages[-1]["content"],
        )

    def test_live_steering_during_command_preserves_multiple_lines(self):
        result, endpoint = self.run_agent_later(
            [tool_response("sleep 1"), text_response("done")],
            "first line\nsecond line\n\n",
            "/exit\n\n",
            full_access=True,
            delay=0.5,
            wait=1.8,
        )
        self.assertIn("live steering queued", result)
        messages = endpoint.requests[1]["messages"]
        self.assertIn(
            "HUMAN STEERING DURING TOOL EXECUTION: first line\nsecond line",
            messages[-1]["content"],
        )

    def test_live_steering_editing_uses_backspace(self):
        output, endpoint = self.run_agent_later(
            [tool_response("sleep 1"), text_response("done")],
            "stop after output" + "\x7f" + "t",
            "\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
            wait=1.8,
        )
        self.assertNotIn("^?", output)
        self.assertNotIn("outpu\x7f", output)
        messages = endpoint.requests[1]["messages"]
        self.assertIn(
            "HUMAN STEERING DURING TOOL EXECUTION: stop after output",
            messages[-1]["content"],
        )

    def test_live_steering_during_request(self):
        result, endpoint = self.run_agent_later(
            [text_response("first"), text_response("done")],
            "prioritize read-only diagnosis\n",
            "continue\n\n/exit\n\n",
            api_timeout="5",
            delay=2,
            wait=3.5,
        )
        self.assertIn("live steering queued", result)
        self.assertEqual(len(endpoint.requests), 2)
        messages = endpoint.requests[1]["messages"]
        steering = next(
            message for message in messages
            if "HUMAN STEERING DURING AI REQUEST" in message.get("content", "")
        )
        self.assertIn(
            "HUMAN STEERING DURING AI REQUEST: prioritize read-only diagnosis",
            steering["content"],
        )

    def test_live_steering_tty_echoes_the_typed_line_once(self):
        endpoint = Endpoint([text_response("done")], delay=2)
        self.addCleanup(endpoint.close)
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "8",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = b""
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"diagnose\r")
        output += read_until(master, b"[live steering active]", 10)
        os.write(master, b"single echo please\n")
        output += read_until(master, b"single echo please", 5)
        os.write(master, b"\n")
        output += read_until(master, b"[live steering queued]", 10)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(b"[AI Response]", output)
        self.assertIn(b"done", output)
        # Exactly two renderings: the agent's own character echo and the
        # "[live steering queued]" notice. A tty-driver echo or a
        # whole-buffer redraw would add a third copy.
        self.assertEqual(output.count(b"single echo please"), 2)

    def test_tty_steering_notice_not_glued_to_cut_off_response(self):
        # A stream that dies mid-answer leaves the last response row
        # without its newline. The queued-steering notice used to print at
        # that mid-row cursor, gluing itself onto the response tail
        # ("All[live steering queued]: ..."). Ending live input after the
        # final flush and its line break keeps the notice on its own row.
        class CorruptAfterContent(SlowResponse):
            # One complete content event, then a malformed chunk header: the
            # scanner fails mid-stream with content already printed, so no
            # retry — the failure path with the cursor mid-row on "All".
            def send(self, client):
                client.sendall(
                    b"HTTP/1.1 200 OK\r\n"
                    b"Content-Type: text/event-stream\r\n"
                    b"Transfer-Encoding: chunked\r\n"
                    b"Connection: close\r\n\r\n"
                )
                piece = (
                    "data: "
                    + json.dumps(
                        {"choices": [{"index": 0, "delta": {"content": "All"}}]},
                        separators=(",", ":"),
                    )
                    + "\n\n"
                ).encode()
                client.sendall(f"{len(piece):x}".encode() + b"\r\n" + piece + b"\r\n")
                # Hold the stream open with the partial answer on screen so
                # a steering line can be committed mid-request, then break
                # the chunked framing: the scanner fails immediately.
                time.sleep(2)
                client.sendall(b"zz\r\n")
                client.close()

        endpoint = Endpoint([CorruptAfterContent([("late\n", 0)])])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "30",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = b""
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"hi\r")
        # The partial answer prints mid-row; a steering line is typed and
        # committed while the stream holds open, then the stream corrupts.
        output += read_until(master, b"[AI Response]:", 10)
        os.write(master, b"looks like you stopped early\r")
        output += read_until(master, b"[live steering inactive]", 15)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(b"[AI Response]:\r\nAll", output)
        self.assertIn(b"error: AI stream chunk header is malformed", output)
        # The notice is intact and starts on its own row, never glued onto
        # the response tail.
        self.assertIn(b"[live steering queued]: looks like you stopped early", output)
        self.assertIn(b"\r\n[live steering queued]: looks like you stopped early", output)
        self.assertNotIn(b"All[live steering queued]", output)

    def test_live_steering_during_request_preserves_multiple_lines(self):
        result, endpoint = self.run_agent_later(
            [text_response("first"), text_response("done")],
            "prioritize safety\nthen summarize\n\n",
            "continue\n\n/exit\n\n",
            api_timeout="5",
            delay=2,
            wait=3.5,
        )
        self.assertIn("live steering queued", result)
        messages = endpoint.requests[1]["messages"]
        steering = next(
            message for message in messages
            if "HUMAN STEERING DURING AI REQUEST" in message.get("content", "")
        )
        self.assertIn(
            "HUMAN STEERING DURING AI REQUEST: prioritize safety\nthen summarize",
            steering["content"],
        )

    def test_live_steering_btw_runs_a_detached_side_question(self):
        # A /btw line typed while a request runs is a command, not a
        # direction for the model: it executes at the drain after the
        # turn's final response, its request is self-contained, and
        # neither the question nor the answer joins the conversation.
        result, endpoint = self.run_agent_later(
            [text_response("first"), text_response("side-answer"), text_response("done")],
            "/btw what about the weather\n",
            "continue\n\n/exit\n\n",
            api_timeout="5",
            delay=2,
            wait=5.5,
        )
        self.assertIn("[btw] side-answer", result)
        side = endpoint.requests[1]
        self.assertEqual(len(side["messages"]), 2)
        self.assertEqual(side["messages"][0]["role"], "system")
        self.assertIn(
            "no conversation history is attached", side["messages"][0]["content"]
        )
        self.assertEqual(side["messages"][1]["role"], "user")
        self.assertEqual(side["messages"][1]["content"], "what about the weather")
        followup = endpoint.requests[2]
        contents = [message.get("content") or "" for message in followup["messages"]]
        self.assertFalse(any("HUMAN STEERING" in content for content in contents))
        joined = "\n".join(contents)
        self.assertNotIn("what about the weather", joined)
        self.assertNotIn("side-answer", joined)

    def test_live_steering_btw_during_command_runs_after_execution(self):
        # The same command typed while a command runs executes at the
        # post-execution drain, between the tool output and the next
        # round's request.
        result, endpoint = self.run_agent_later(
            [tool_response("sleep 1"), text_response("side-answer"), text_response("done")],
            "/btw why sleep\n",
            "\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
            wait=3.2,
        )
        self.assertIn("[btw] side-answer", result)
        side = endpoint.requests[1]
        self.assertEqual(side["messages"][1]["content"], "why sleep")
        round_request = endpoint.requests[2]
        contents = [message.get("content") or "" for message in round_request["messages"]]
        self.assertFalse(any("HUMAN STEERING" in content for content in contents))
        self.assertNotIn("/btw", "\n".join(contents))

    def test_live_steering_btw_line_leaves_other_lines_as_steering(self):
        # The /btw line is pulled out of the queued steering; the other
        # lines still reach the model as one steering message.
        result, endpoint = self.run_agent_later(
            [tool_response("sleep 1"), text_response("side-answer"), text_response("done")],
            "keep going\n/btw side question\n",
            "\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
            wait=3.2,
        )
        self.assertIn("[btw] side-answer", result)
        side = endpoint.requests[1]
        self.assertEqual(side["messages"][1]["content"], "side question")
        round_request = endpoint.requests[2]
        steering = next(
            message for message in round_request["messages"]
            if "HUMAN STEERING DURING TOOL EXECUTION" in (message.get("content") or "")
        )
        self.assertIn("HUMAN STEERING DURING TOOL EXECUTION: keep going", steering["content"])
        self.assertNotIn("/btw", steering["content"])

    def test_live_steering_bare_btw_prints_the_usage_hint(self):
        # Bare /btw queued as live steering matches the prompt's shape:
        # the usage hint, and no request for it.
        result, endpoint = self.run_agent_later(
            [tool_response("sleep 1"), text_response("done")],
            "/btw\n",
            "\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
            wait=1.8,
        )
        self.assertIn(
            "usage: /btw <question> asks the model one side question", result
        )
        self.assertEqual(len(endpoint.requests), 2)

    def test_live_steering_force_runs_at_the_break(self):
        # A /force line queued while a command runs executes at the
        # post-execution drain: the mode flips for the rest of the run —
        # the first command ran under full access, the second meets the
        # approval prompt it reintroduces — and the line never rides to
        # the model as steering text.
        result, endpoint = self.run_agent_later(
            [
                tool_response("printf 'first\\n'"),
                tool_response("printf 'second\\n'"),
                text_response("done"),
            ],
            "/force\n",
            "n\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
            live_delay=0.2,
            wait=3.2,
        )
        self.assertIn("first", result)
        self.assertIn("[force mode is now OFF]", result)
        contents = [
            message.get("content") or ""
            for message in endpoint.requests[1]["messages"]
        ]
        self.assertFalse(any("HUMAN STEERING" in content for content in contents))
        self.assertNotIn("/force", "\n".join(contents))
        refused = [
            message.get("content") or ""
            for message in endpoint.requests[2]["messages"]
            if message["role"] == "tool"
        ]
        self.assertTrue(
            any("Execution refused by the human" in content for content in refused)
        )
        self.assertEqual(len(endpoint.requests), 3)

    def test_live_steering_force_line_leaves_other_lines_as_steering(self):
        # The whitelisted line is pulled out of the queued steering; the
        # other lines still reach the model as one steering message.
        result, endpoint = self.run_agent_later(
            [tool_response("sleep 1"), text_response("done")],
            "keep going\n/force\n",
            "\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
            live_delay=0.2,
            wait=3.2,
        )
        self.assertIn("[force mode is now OFF]", result)
        steering = next(
            message for message in endpoint.requests[1]["messages"]
            if "HUMAN STEERING DURING TOOL EXECUTION" in (message.get("content") or "")
        )
        self.assertIn(
            "HUMAN STEERING DURING TOOL EXECUTION: keep going", steering["content"]
        )
        self.assertNotIn("/force", steering["content"])

    def test_steer_menu_command_runs_on_the_spot(self):
        # The [s]teer menu between one request and the next is itself a
        # break: a /force typed as its answer runs there and the menu
        # re-prompts, instead of dying as an invalid answer with no
        # notice at all. The direction queued during the request still
        # rides to the model; the command line never does.
        result, endpoint = self.run_agent_later(
            [tool_response("sleep 1"), text_response("done")],
            "go on\n",
            "a\n/force\n\n/exit\n\n",
            delay=0.5,
            live_delay=0.2,
            wait=3.2,
        )
        self.assertIn("[force mode is now ON; commands run without approval]", result)
        self.assertNotIn("Please answer s, Enter, or q.", result)
        self.assertIn("go on", result)
        steering = next(
            message for message in endpoint.requests[1]["messages"]
            if "HUMAN STEERING DURING TOOL EXECUTION" in (message.get("content") or "")
        )
        self.assertIn(
            "HUMAN STEERING DURING TOOL EXECUTION: go on", steering["content"]
        )
        self.assertNotIn("/force", steering["content"])
        self.assertEqual(len(endpoint.requests), 2)

    def test_approval_menu_command_runs_on_the_spot(self):
        # The one-letter approval menus take the same command lines: a
        # /force typed at [a]llow flips the mode, prints its notice, and
        # the menu re-prompts for the decision still pending.
        result, endpoint = self.run_agent_later(
            [tool_response("printf 'out\\n'"), text_response("done")],
            "",
            "/force\na\n/exit\n\n",
            delay=0.5,
            live_delay=0.2,
            wait=1.8,
        )
        self.assertIn("[force mode is now ON; commands run without approval]", result)
        self.assertNotIn("Please answer a, e, s, n, t, f, or q.", result)
        self.assertIn("out", result)
        self.assertEqual(len(endpoint.requests), 2)

    def test_live_steering_command_argument_stays_steering(self):
        # The whitelist matches the [You] prompt's shape exactly: a
        # /force with an argument is not the command, so it rides to
        # the model as steering text.
        result, endpoint = self.run_agent_later(
            [tool_response("sleep 1"), text_response("done")],
            "/force now\n",
            "\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
            live_delay=0.2,
            wait=3.2,
        )
        self.assertNotIn("force mode is now", result)
        steering = next(
            message for message in endpoint.requests[1]["messages"]
            if "HUMAN STEERING DURING TOOL EXECUTION" in (message.get("content") or "")
        )
        self.assertIn("/force now", steering["content"])

    def test_live_steering_model_switches_the_next_request(self):
        # /model queued while the turn's final response is awaited
        # executes at the after-response drain: the next request carries
        # the new model, and the line never joins the history.
        result, endpoint = self.run_agent_later(
            [text_response("first"), text_response("done")],
            "/model other-model\n",
            "continue\n\n/exit\n\n",
            api_timeout="5",
            delay=2,
            wait=5.5,
        )
        self.assertIn("[model is now other-model]", result)
        self.assertEqual(endpoint.requests[1]["model"], "other-model")
        contents = [
            message.get("content") or ""
            for message in endpoint.requests[1]["messages"]
        ]
        self.assertFalse(any("HUMAN STEERING" in content for content in contents))
        self.assertNotIn("/model", "\n".join(contents))

    def test_live_steering_wrapup_repoints_the_grace_in_flight(self):
        # /wrapup 1 queued mid-flight runs at the first drain, and the
        # grace entry reads the live value: the budget-8 turn that would
        # clamp to a 2-request grace takes 1 instead, re-pointed while
        # the budget still runs.
        result, endpoint = self.run_agent_later(
            [tool_response("printf 'r1\\n'")] * 8 + [text_response("done")],
            "/wrapup 1\n",
            "\n\n/exit\n\n",
            full_access=True,
            extra_env={"AI_TOOL_ROUNDS": "8"},
            delay=0.5,
            live_delay=0.2,
            wait=6.5,
        )
        self.assertIn("[wrapup: 1 rounds from the next grace]", result)
        self.assertIn("[wrap-up grace entered: 1 request left]", result)
        self.assertEqual(len(endpoint.requests), 9)
        self.assertNotIn("tools", endpoint.requests[8])
        messages = endpoint.requests[8]["messages"]
        self.assertEqual(messages[-1]["role"], "user")
        self.assertIn("carries no tools", messages[-1]["content"])
        for request in endpoint.requests:
            contents = [
                message.get("content") or ""
                for message in request["messages"]
            ]
            self.assertFalse(any("HUMAN STEERING" in content for content in contents))

    def test_live_steering_command_with_terminator_leaves_no_steering(self):
        # The TUI submits a live line as the text plus the blank that
        # completes the direction, so the blob carries "/force\n\n".
        # The command runs and the blank is dropped — a terminator,
        # never content — leaving nothing to wrap: the model never sees
        # a steering message that is empty after its header.
        result, endpoint = self.run_agent_later(
            [tool_response("sleep 1"), text_response("done")],
            "/force\n\n",
            "\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
            live_delay=0.2,
            wait=3.2,
        )
        self.assertIn("[force mode is now OFF]", result)
        for request in endpoint.requests:
            contents = [
                message.get("content") or ""
                for message in request["messages"]
            ]
            self.assertFalse(
                any("HUMAN STEERING" in content for content in contents)
            )
        self.assertEqual(len(endpoint.requests), 2)

    def test_refused_command_btw_steer_runs_the_side_question(self):
        # Steering composed at the [steer]: prompt rides the same blob,
        # so its /btw line runs as the command instead of shipping to
        # the model as a direction.
        result, endpoint = self.run_agent(
            [
                tool_response("printf 'not-run\\n'"),
                text_response("side-answer"),
                text_response("changed"),
            ],
            "diagnose\n\ns\n/btw why skipped\n\n\n/exit\n\n",
        )
        self.assertIn("[btw] side-answer", result.stdout)
        side = endpoint.requests[1]
        self.assertEqual(side["messages"][1]["content"], "why skipped")
        followup = endpoint.requests[2]
        contents = [message.get("content") or "" for message in followup["messages"]]
        self.assertFalse(any("HUMAN STEERING" in content for content in contents))
        self.assertNotIn("/btw", "\n".join(contents))

    def test_esc_during_command_keeps_queued_btw_line_from_running(self):
        # An ESC that stops the command claims the post-execution break:
        # the queued /btw line must not run as a command there - its
        # ESC-cancel would clear the interrupt flags and let the run
        # continue past the gesture. No side request, no [btw] line, and
        # the turn unwinds as it would without the command.
        result, endpoint = self.run_agent_later(
            [tool_response("sleep 2"), text_response("unreached")],
            "/btw why interrupted\n\x1b",
            "\n\n/exit\n\n",
            full_access=True,
            command_timeout="5",
            delay=0.5,
            live_delay=1.2,
            wait=3.0,
        )
        self.assertNotIn("[btw]", result)
        self.assertIn("request interrupted", result)
        self.assertEqual(len(endpoint.requests), 1)

    def test_apply_patch_edits_file_after_approval(self):
        workspace = self.make_workspace({"app.txt": "keep\nold line\nkeep too\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "old line\n"
            "=======\n"
            "new line\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("[AI requests patch]", result.stdout)
        self.assertIn("old line", result.stdout)
        self.assertIn(
            "[patch applied: 1 hunk, +1 -1 lines] to app.txt", result.stdout
        )
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "keep\nnew line\nkeep too\n")
        replies = self.tool_replies(endpoint)
        self.assertIn("[patch applied: 1 hunk, +1 -1 lines] to app.txt", replies[0]["content"])


    def stage_file(self, workspace):
        """git init + add in `workspace`, so a commit request has a payload."""
        env = {"PATH": os.environ["PATH"], "HOME": self.scratch_home()}
        subprocess.run(["git", "init", "-q"], cwd=workspace, env=env, check=True)
        subprocess.run(["git", "add", "tracked.txt"], cwd=workspace, env=env, check=True)

    def test_commit_approval_shows_staged_stat_before_prompt(self):
        workspace = self.make_workspace({"tracked.txt": "one\n"})
        self.stage_file(workspace)
        endpoint = Endpoint(
            [tool_response("git commit -m 'add tracked'"), text_response("done")]
        )
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        master, slave = pty.openpty()
        env = {
            "AI_API_URL": "http://127.0.0.1:%d/v1" % endpoint.port,
            "AI_TIMEOUT_SECONDS": "8",
            "AI_COMMAND_TIMEOUT_SECONDS": "2",
            "PATH": os.environ["PATH"],
            "HOME": self.scratch_home(),
            "NO_COLOR": "1",
        }
        process = subprocess.Popen(
            [EXECUTABLE, "-C", workspace],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env=env,
            start_new_session=True,
        )
        os.close(slave)
        register_pty_cleanup(self, process, master)
        # Wait for the prompt before the first write: the pty starts in
        # cooked mode, so an early \r is translated to \n and the line
        # editor treats the message as a soft newline instead of a submit.
        self.assertTrue(read_until(master, b"[You]: ", 10))
        os.write(master, b"diagnose\r")
        output = read_until(master, b"[a]llow", 10)
        request_index = output.find(b"[AI requests command]: git commit")
        staged_index = output.find(b"[staged]:")
        prompt_index = output.find(b"[a]llow")
        self.assertGreaterEqual(request_index, 0)
        self.assertGreaterEqual(staged_index, 0)
        self.assertLess(staged_index, prompt_index)
        self.assertIn(b"1 file changed", output)
        os.write(master, b"a\r")
        read_until(master, b"done", 10)
        self.assertEqual(len(endpoint.requests), 2)

    def test_full_access_shows_no_staged_stat(self):
        workspace = self.make_workspace({"tracked.txt": "one\n"})
        self.stage_file(workspace)
        result, endpoint = self.run_agent(
            [tool_response("git commit -m 'add tracked'"), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
            full_access=True,
        )
        self.assertIn("done", result.stdout)
        self.assertNotIn("[staged]:", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)

    def test_trusted_command_skips_staged_stat(self):
        workspace = self.make_workspace({"tracked.txt": "one\n"})
        self.stage_file(workspace)
        result, endpoint = self.run_agent(
            [tool_response("git commit -m 'first'"), tool_response("git commit -m 'second'"),
             text_response("done")],
            "diagnose\n\nt\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("[staged]:", result.stdout)
        self.assertIn("[trust] git for this session", result.stdout)
        self.assertIn("[trusted] git commit -m 'second'", result.stdout)
        self.assertEqual(result.stdout.count("[staged]:"), 1)
        self.assertEqual(len(endpoint.requests), 3)

    def test_non_repository_shows_no_staged_stat(self):
        workspace = self.make_workspace({"plain.txt": "text\n"})
        result, endpoint = self.run_agent(
            [tool_response("git commit -m 'no repo'"), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("[AI requests command]: git commit", result.stdout)
        self.assertIn("[a]llow", result.stdout)
        self.assertNotIn("[staged]:", result.stdout)
        self.assertIn("done", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
