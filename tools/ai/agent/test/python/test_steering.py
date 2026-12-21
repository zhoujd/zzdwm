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
        # The parked note was the bug: a line typed mid-request drained
        # into the window after the final reply and no request followed
        # it, so the model never saw the ask until the user's next prompt
        # happened to carry it. The drained note now extends the turn with
        # one more round, the way a pending tool round does, and the model
        # answers it before the turn ends.
        result, endpoint = self.run_agent_later(
            [text_response("first"), text_response("acknowledged: read-only")],
            "prioritize read-only diagnosis\n",
            "/exit\n\n",
            api_timeout="8",
            delay=2,
            wait=6,
        )
        self.assertIn("live steering queued", result)
        self.assertIn("acknowledged: read-only", result)
        # Exactly two requests: the prompt's own, then the continuation the
        # drained note drew - without any further prompt from the user.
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
        # The note is the request's last message: the newest ask the model
        # reads, with nothing trailing it.
        self.assertIs(steering, messages[-1])

    def test_live_steering_never_replaces_the_task_pin(self):
        # Each prompt through the funnel replaces the STANDING REQUEST pin;
        # a steering note only redirects the current task, so it never
        # re-pins. The transcript's _task lines record the replacements
        # and only those: the mid-request note appears as a plain user
        # line beside them.
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        result, endpoint = self.run_agent_later(
            [
                text_response("first"),
                text_response("steered"),
                text_response("second answer"),
            ],
            "mid note\n",
            "turn-02\n\n/exit\n\n",
            flags=("-S", "pins"),
            cwd=workspace.name,
            api_timeout="8",
            delay=2,
            wait=6,
        )
        self.assertIn("live steering queued", result)
        self.assertIn("second answer", result)
        lines = self.read_session(workspace.name, "pins.jsonl")
        tasks = [line["content"] for line in lines if line.get("role") == "_task"]
        self.assertEqual(tasks, ["diagnose", "turn-02"])
        notes = [
            line["content"]
            for line in lines
            if line.get("role") == "user"
            and "HUMAN STEERING DURING AI REQUEST" in line["content"]
        ]
        # The queued line keeps its newline, the way the tty echo left it.
        self.assertEqual(notes, ["HUMAN STEERING DURING AI REQUEST: mid note\n"])

    def test_live_steering_tty_echoes_the_typed_line_once(self):
        # The drained note now extends the turn with a continuation round,
        # so the script needs a reply for it; /exit waits for that reply to
        # land, or the poller would capture it as one more steering line.
        endpoint = Endpoint([text_response("done"), text_response("after")], delay=2)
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
        output += read_until(master, b"after", 15)
        # /exit only once the idle prompt is back: written while the
        # continuation round still owns stdin, the poller would capture it
        # as one more steering line instead of the exit command.
        output += read_until(master, b"[You]: ", 10)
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
            "/exit\n\n",
            api_timeout="8",
            delay=2,
            wait=6,
        )
        self.assertIn("live steering queued", result)
        # The continuation round the note drew carries the whole multiline
        # direction, embedded newlines intact.
        self.assertEqual(len(endpoint.requests), 2)
        messages = endpoint.requests[1]["messages"]
        steering = next(
            message for message in messages
            if "HUMAN STEERING DURING AI REQUEST" in message.get("content", "")
        )
        self.assertIn(
            "HUMAN STEERING DURING AI REQUEST: prioritize safety\nthen summarize",
            steering["content"],
        )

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


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
