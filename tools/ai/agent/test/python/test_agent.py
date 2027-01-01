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
    AgentHarness, ROOT, EXECUTABLE, TUI_EXECUTABLE, read_until,
    register_pty_cleanup, register_reap_cleanup, quiet_tmux_kill_session,
    quiet_tmux_kill_server, tool_response, named_tool_response,
    text_response, sse_response, task_state_response, ProgressTestRunner,
    Endpoint, SlowResponse, claim_pty_controlling_terminal
)


def reasoning_storm(count):
    """Raw reasoning_content events, as a reasoning model emits them before
    its first answer token. The scanner skips them, but their raw bytes must
    not exhaust the receive buffer."""
    return [
        "data: "
        + json.dumps(
            {"choices": [{"index": 0, "delta": {"reasoning_content": "w" * 96}}]},
            separators=(",", ":"),
        )
        for _ in range(count)
    ]

class AgentTests(AgentHarness):

    def test_quiet_folds_command_output_on_screen(self):
        # seq 1 200 writes 692 bytes; the fold hides them all — the command
        # line and exit status stay, the model's tool result keeps the full
        # output, so the fold is display-only. Each slash command submits
        # with its own empty line, like every prompt.
        result, endpoint = self.run_agent(
            [tool_response("seq 1 200"), text_response("done")],
            "/quiet\n\ndiagnose\n\na\n\n\n/exit\n\n",
        )
        self.assertIn("[quiet mode is now ON", result.stdout)
        self.assertIn("[AI requests command]: seq 1 200", result.stdout)
        self.assertIn("[output folded: 692 bytes, exit status 0", result.stdout)
        self.assertNotIn("\n7\n8\n9\n", result.stdout)
        self.assertNotIn("199\n200", result.stdout, "the fold peeked at the output tail")
        model_content = endpoint.requests[-1]["messages"][-1]["content"]
        self.assertIn("\n7\n8\n9\n", model_content, "the fold reached the model's tool result")
        self.assertIn("199\n200", model_content, "the model lost the output tail")

    def test_quiet_flag_folds_from_the_banner_on(self):
        result, endpoint = self.run_agent(
            [tool_response("seq 1 200"), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            flags=["--quiet"],
        )
        self.assertIn("Command and tool output fold on screen (--quiet)", result.stdout)
        self.assertIn("[command output folded]\n", result.stdout)
        self.assertIn("[output folded: 692 bytes, exit status 0", result.stdout)
        self.assertNotIn("\n7\n8\n9\n", result.stdout)
        self.assertNotIn("199\n200", result.stdout, "the fold peeked at the output tail")
        self.assertIn("\n7\n8\n9\n", endpoint.requests[-1]["messages"][-1]["content"])

    def test_quiet_one_shot_fold_omits_slash_quiet_pointer(self):
        # /quiet is an interactive command, and a one-shot run has no
        # prompt to type it at, so the fold marker stops advising it there.
        result, endpoint = self.run_agent(
            [tool_response("seq 1 200"), text_response("done")],
            exec_prompt="diagnose",
            full_access=True,
            flags=["--quiet"],
        )
        self.assertIn("[output folded: 692 bytes, exit status 0]", result.stdout)
        self.assertNotIn("/quiet", result.stdout)
        self.assertNotIn("199\n200", result.stdout, "the fold peeked at the output tail")
        self.assertIn("199\n200", endpoint.requests[-1]["messages"][-1]["content"])

    def test_quiet_toggle_restores_full_output(self):
        result, _ = self.run_agent(
            [tool_response("seq 1 30"), text_response("done")],
            "/quiet\n\n/quiet\n\ndiagnose\n\na\n\n\n/exit\n\n",
        )
        self.assertIn("[quiet mode is now ON", result.stdout)
        self.assertIn(
            "[quiet mode is now OFF; command and tool output stream in full]", result.stdout
        )
        self.assertNotIn("[output folded", result.stdout)
        self.assertIn("\n7\n8\n9\n", result.stdout)

    def test_quiet_never_folds_shell_mode_commands(self):
        result, _ = self.run_agent(
            [text_response("unused")],
            "/quiet\n\n!seq 1 30\n\n/exit\n\n",
        )
        self.assertIn("[quiet mode is now ON", result.stdout)
        self.assertIn("[shell command]: seq 1 30", result.stdout)
        self.assertIn("\n7\n8\n9\n", result.stdout)
        self.assertNotIn("[output folded", result.stdout)

    def test_quiet_folds_tool_bodies_on_screen(self):
        # The built-in tools' bodies fold under /quiet exactly like
        # command output: the marker lines stay, the screen skips the
        # bulk, and the model's tool results keep the full content — the
        # fold is display-only. read_file and grep stand in for the five
        # body-printing tools; the read-only path needs no approval.
        big = "".join(f"line-{i}\n" for i in range(1, 201))
        workspace = self.make_workspace(
            {
                "big.txt": big,
                "note.txt": "alpha needle\nbeta needle\nplain row\n",
            }
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"path": "big.txt"}),
                named_tool_response("grep", {"pattern": "needle"}),
                text_response("done"),
            ],
            "/quiet\n\ndiagnose\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("[quiet mode is now ON", result.stdout)
        self.assertIn("[AI reads file]: big.txt", result.stdout)
        # The fold counts the numbered lines the model receives, so the
        # byte total is the tab-prefixed form, not the raw file size.
        numbered = "".join(f"{i}\tline-{i}\n" for i in range(1, 201))
        self.assertIn(f"[output folded: {len(numbered)} bytes, file content", result.stdout)
        self.assertNotIn("\nline-150\n", result.stdout, "the fold peeked at the file body")
        self.assertIn("[AI greps]: needle", result.stdout)
        self.assertIn(", grep matches", result.stdout)
        self.assertNotIn("alpha needle", result.stdout, "the fold peeked at the grep body")
        self.assertEqual(result.stdout.count("[output folded:"), 2)
        read_round = "".join(
            message.get("content") or "" for message in endpoint.requests[1]["messages"]
        )
        self.assertIn("line-150", read_round, "the fold reached the model's tool result")
        grep_round = "".join(
            message.get("content") or "" for message in endpoint.requests[2]["messages"]
        )
        self.assertIn("alpha needle", grep_round, "the model lost the grep matches")

    def test_force_choice_enables_full_access_at_runtime(self):
        result, endpoint = self.run_agent(
            [
                tool_response("printf 'first\\n'"),
                tool_response("printf 'second\\n'"),
                text_response("done"),
            ],
            "diagnose\n\nf\n/exit\n\n",
        )
        self.assertIn("[force mode is now ON; commands run without approval]", result.stdout)
        self.assertIn("first", result.stdout)
        self.assertIn("second", result.stdout)
        self.assertEqual(result.stdout.count("[a]llow"), 1)
        self.assertEqual(len(endpoint.requests), 3)

    def test_shell_mode_escapes_output_for_context(self):
        result, endpoint = self.run_agent(
            [text_response("ok")],
            "!echo '<tag> & text'\n\nnext\n\n/exit\n\n",
        )
        self.assertIn("<tag> & text", result.stdout)
        shell_messages = [
            message
            for message in endpoint.requests[0]["messages"]
            if message["role"] == "user" and "<bash-input>" in message["content"]
        ]
        self.assertEqual(len(shell_messages), 1)
        content = shell_messages[0]["content"]
        self.assertIn(
            "<bash-input>echo &apos;&lt;tag&gt; &amp; text&apos;</bash-input>", content
        )
        self.assertIn("&lt;tag&gt; &amp; text", content)

    def test_shell_mode_usage_hint_without_command(self):
        result, endpoint = self.run_agent(
            [text_response("unused")],
            "!\n\n/exit\n\n",
        )
        self.assertIn("usage: ! <command>", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)

    def test_status_notices_start_on_fresh_line_after_log_tail(self):
        # A log tail without a trailing newline (pytest dots are the real
        # case) leaves the cursor mid-line; the next notice must step below
        # it instead of gluing to the tail.
        responses = [
            named_tool_response("job", {"action": "start", "command": "printf abcdef"}),
            named_tool_response("job", {"action": "status", "id": 1}),
        ]
        responses.extend(tool_response("true") for _ in range(11))
        responses.append(text_response("done"))
        result, endpoint = self.run_agent(
            responses,
            "fill the window\n\n/exit\n\n",
            full_access=True,
            timeout=30,
        )
        # The raw tail updates the partial-line flag, so the very next
        # notice steps to a fresh line (pre-fix it glued as
        # "abcdef[AI request active, ...]"): the third request's banner
        # follows the nearest job-log tail with exactly one newline
        # between them — never abutting the unterminated tail.
        banner = result.stdout.find("[AI request active, round 3/128")
        tail = result.stdout.rfind("abcdef", 0, banner)
        self.assertGreater(banner, -1)
        self.assertGreater(tail, -1)
        self.assertEqual(result.stdout[tail + len("abcdef"):banner], "\n")
        self.assertIn("[AI request active, round 3/128, patch 0]", result.stdout)

    def test_clean_without_home_sweeps_tmp_only(self):
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        home_jobs, tmp_jobs = self.make_job_log_dirs(home)
        # No HOME in the environment, so the ~/.ai/jobs sweep is skipped
        # entirely and the singular report covers one planted log.
        open(os.path.join(tmp_jobs, "1.log"), "w").close()
        result = self.run_clean(["--clean"], None)
        self.assertEqual(result.returncode, 0)
        self.assertIn("[1 job log cleaned]", result.stdout)
        self.assertEqual(os.listdir(tmp_jobs), [])

    def test_one_shot_sends_prompt_and_exits(self):
        result, endpoint = self.run_agent(
            [tool_response("printf 'one-shot\\n'"), text_response("done")],
            full_access=True,
            exec_prompt="/exit should be sent verbatim",
        )
        self.assertIn("one-shot", result.stdout)
        self.assertIn("done", result.stdout)
        self.assertNotIn("[bye]", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)
        self.assertEqual(
            endpoint.requests[0]["messages"][-1]["content"],
            "/exit should be sent verbatim",
        )

    def test_one_shot_assembles_files_stdin_and_prompt(self):
        with tempfile.TemporaryDirectory() as workspace:
            source = os.path.join(workspace, "source.txt")
            with open(source, "w", encoding="utf-8") as handle:
                handle.write("file <value> & \"path\"")
            result, endpoint = self.run_agent(
                [text_response("done")],
                "piped <input> & text\n",
                cwd=workspace,
                exec_prompt="final & <prompt>",
                files=("source.txt",),
            )
        content = endpoint.requests[0]["messages"][-1]["content"]
        self.assertIn(
            '<file path="source.txt">\nfile &lt;value&gt; &amp; &quot;path&quot;\n</file>',
            content,
        )
        self.assertIn("<stdin>\npiped &lt;input&gt; &amp; text\n\n</stdin>", content)
        self.assertTrue(content.endswith("final & <prompt>"))

    def test_one_shot_rejects_binary_context(self):
        with tempfile.TemporaryDirectory() as workspace:
            source = os.path.join(workspace, "binary")
            with open(source, "wb") as handle:
                handle.write(b"text\x00file")
            process = subprocess.run(
                [EXECUTABLE, "-f", source, "-exec", "diagnose"],
                input=b"",
                capture_output=True,
                timeout=5,
                env={
                    "AI_API_URL": "http://127.0.0.1:1/v1",
                    "PATH": os.environ["PATH"],
                },
            )
        self.assertEqual(process.returncode, 1)
        self.assertIn(b"contains a NUL byte", process.stdout + process.stderr)

    def test_workspace_agents_md_is_pinned_at_startup(self):
        workspace = self.make_workspace(
            {"AGENTS.md": "Always answer in rhyme.\n"}
        )
        _, endpoint = self.run_agent(
            [text_response("done")], exec_prompt="diagnose", workspace=workspace
        )
        system_text = self.system_content(endpoint)
        self.assertIn("Project instructions from AGENTS.md", system_text)
        self.assertIn("Always answer in rhyme.", system_text)

    def test_workspace_without_agents_md_pins_nothing(self):
        workspace = self.make_workspace({"notes.txt": "hello\n"})
        _, endpoint = self.run_agent(
            [text_response("done")], exec_prompt="diagnose", workspace=workspace
        )
        self.assertNotIn("AGENTS.md", self.system_content(endpoint))

    def test_no_agents_flag_skips_the_instructions_pin(self):
        workspace = self.make_workspace(
            {"AGENTS.md": "Always answer in rhyme.\n"}
        )
        _, endpoint = self.run_agent(
            [text_response("done")],
            exec_prompt="diagnose",
            workspace=workspace,
            flags=["--no-agents"],
        )
        self.assertNotIn("AGENTS.md", self.system_content(endpoint))

    def test_oversized_agents_md_is_truncated_with_a_read_pointer(self):
        workspace = self.make_workspace(
            {"AGENTS.md": "x" * 40000 + "\nrhyme at the end\n"}
        )
        _, endpoint = self.run_agent(
            [text_response("done")], exec_prompt="diagnose", workspace=workspace
        )
        system_text = self.system_content(endpoint)
        self.assertIn("[truncated at 32768 bytes", system_text)
        self.assertIn("read_file AGENTS.md pages through the rest", system_text)
        # The tail past the cap never reached the pin.
        self.assertNotIn("rhyme at the end", system_text)

    def test_agents_md_pins_when_no_workspace_is_scoped(self):
        # Without -C the run starts in the launch directory, and that
        # directory's AGENTS.md answers — the same root the working-
        # directory message names.
        workspace = self.make_workspace(
            {"AGENTS.md": "Always answer in rhyme.\n"}
        )
        _, endpoint = self.run_agent(
            [text_response("done")], exec_prompt="diagnose", cwd=workspace
        )
        self.assertIn("Always answer in rhyme.", self.system_content(endpoint))

    def test_new_rereads_a_shrunk_agents_md_without_the_old_tail(self):
        # /new re-reads the file, and a smaller file must not carry the
        # bytes of the earlier, larger read into the new pin.
        workspace = self.make_workspace({"AGENTS.md": "x" * 40000})

        def shrink_file():
            with open(os.path.join(workspace, "AGENTS.md"), "w") as handle:
                handle.write("short rules\n")

        shrink = threading.Timer(0.3, shrink_file)
        shrink.start()
        self.addCleanup(shrink.join)
        _, endpoint = self.run_agent_later(
            [text_response("first"), text_response("second")],
            "/new\n\nagain\n\n",
            "/exit\n\n",
            workspace=workspace,
            live_delay=1.5,
        )
        self.assertEqual(len(endpoint.requests), 2)
        system_text = self.system_prompt_text(endpoint.requests[1])
        self.assertIn("short rules", system_text)
        self.assertNotIn("[truncated", system_text)
        # The tail of the first, larger read never reaches the new pin.
        self.assertNotIn("xxxx", system_text)

    def test_one_shot_omits_banner_but_states_working_directory(self):
        with tempfile.TemporaryDirectory() as workspace:
            resolved = os.path.realpath(workspace)
            result, endpoint = self.run_agent(
                [text_response("done")], exec_prompt="diagnose", workspace=workspace
            )
        self.assertNotIn("Workspace:", result.stdout)
        self.assertIn(
            f"Working directory: {resolved}", self.system_content(endpoint)
        )

    def test_one_shot_prints_run_info_before_the_first_request(self):
        # One line, and the first thing on screen: a -e run stays otherwise
        # silent until the model answers, and this names what is answering.
        result, endpoint = self.run_agent(
            [text_response("done")], exec_prompt="diagnose", model="cli-model"
        )
        info = result.stdout.splitlines()[0]
        self.assertTrue(info.startswith("ai "), info)
        self.assertIn("one-shot", info)
        self.assertIn("Model: cli-model", info)
        self.assertIn(
            f"Endpoint: http://127.0.0.1:{endpoint.port}/v1/chat/completions", info
        )

    def test_one_shot_omits_request_status_markers(self):
        # A plain -e run never prints the "[AI request active]" pair, so it
        # is not left with closing markers either; interactive runs, whose
        # requests are bracketed by both, keep them.
        result, _ = self.run_agent([text_response("done")], exec_prompt="diagnose")
        self.assertNotIn("[AI request inactive]", result.stdout)
        self.assertNotIn("[live steering inactive]", result.stdout)
        interactive, _ = self.run_agent(
            [text_response("done")], "diagnose\n\n/exit\n\n"
        )
        self.assertIn("[AI request inactive]", interactive.stdout)
        self.assertIn("[live steering inactive]", interactive.stdout)

    def test_model_override_takes_precedence(self):
        result, endpoint = self.run_agent(
            [text_response("done")],
            exec_prompt="diagnose",
            model="cli-model",
        )
        self.assertEqual(endpoint.requests[0]["model"], "cli-model")

    def test_interactive_attachment_preloads_first_prompt(self):
        with tempfile.TemporaryDirectory() as workspace:
            source = os.path.join(workspace, "source.txt")
            with open(source, "w", encoding="utf-8") as handle:
                handle.write("attached <value>")
            result, endpoint = self.run_agent(
                [text_response("done")],
                "diagnose\n\n/exit\n\n",
                cwd=workspace,
                files=("source.txt",),
            )
        content = endpoint.requests[0]["messages"][-1]["content"]
        self.assertIn(
            '<file path="source.txt">\nattached &lt;value&gt;\n</file>', content
        )
        self.assertTrue(content.endswith("diagnose"))

    def test_file_attachment_applies_to_one_prompt(self):
        with tempfile.TemporaryDirectory() as workspace:
            source = os.path.join(workspace, "source.txt")
            with open(source, "w", encoding="utf-8") as handle:
                handle.write("attached <value>")
            result, endpoint = self.run_agent(
                [text_response("first"), text_response("done")],
                "/file source.txt\n\nfirst\n\nsecond\n\n/exit\n\n",
                cwd=workspace,
            )
        first = endpoint.requests[0]["messages"][-1]["content"]
        second = endpoint.requests[1]["messages"][-1]["content"]
        self.assertIn('<file path="source.txt">', first)
        self.assertNotIn("<file path=", second)
        self.assertTrue(second.endswith("second"))

    def test_attachment_without_prompt_exits(self):
        process = subprocess.run(
            [EXECUTABLE, "-f", "source.txt"],
            input="",
            text=True,
            capture_output=True,
            timeout=5,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "PATH": os.environ["PATH"],
            },
        )
        self.assertEqual(process.returncode, 0)

    def test_one_shot_requires_prompt(self):
        process = subprocess.run(
            [EXECUTABLE, "-exec"],
            text=True,
            capture_output=True,
            timeout=5,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "PATH": os.environ["PATH"],
            },
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("-exec requires a non-empty prompt", process.stderr)

    def test_utf8_output_is_preserved(self):
        result, endpoint = self.run_agent(
            [tool_response("printf '中文 UTF-8\\n'"), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
        )
        self.assertIn("中文 UTF-8", result.stdout)
        self.assertIn(
            "中文 UTF-8", endpoint.requests[1]["messages"][-1]["content"]
        )

    def test_export_after_new_reports_empty_conversation(self):
        result, endpoint = self.run_agent(
            [text_response("done")],
            "say hi\n\n/new\n\n/export\n\n/exit\n\n",
        )
        self.assertIn("[export] nothing to export yet", result.stdout)

    def test_tty_multiline_cj_newline_enter_submit(self):
        endpoint = Endpoint([text_response("done")])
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
                "AI_TIMEOUT_SECONDS": "8",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = read_until(master, b"[You]: ", 10)
        self.assertIn(b"Multiline: C-J newline, Enter submit", output)
        self.assertNotIn(b"Multiline input ends with an empty line", output)
        os.write(master, b"first line")
        os.write(master, b"\n")
        output += read_until(master, b"[...]: ", 5)
        os.write(master, b"second line")
        os.write(master, b"\r")
        output += read_until(master, b"[AI Response]", 10)
        # /exit must land after the editor's keyboard protocol is live,
        # not in the canonical window before it; the prompt may have
        # ridden in the response chunk already.
        tail = output[output.rfind(b"[AI Response]"):]
        if b"[You]: " not in tail:
            output += read_until(master, b"[You]: ", 10)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(b"second line", output)
        messages = endpoint.requests[0]["messages"]
        user = next(m for m in messages if m["role"] == "user")
        self.assertIn("first line\nsecond line", user["content"])

    def test_ctrl_c_at_idle_prompt_keeps_landing_on_its_own_row(self):
        # The idle prompt is an open typing row the editor leaves the
        # cursor on, and a real Ctrl-C there exits with the row still
        # open — the landing report used to glue straight onto
        # "[You]: ". The pty must be the agent's controlling terminal
        # so \x03 delivers SIGINT exactly as the user's terminal does.
        endpoint = Endpoint([])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        workspace = self.make_workspace({})
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE, "-C", workspace],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "8",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
                "HOME": self.scratch_home(),
            },
            preexec_fn=claim_pty_controlling_terminal,
        )
        os.close(slave)
        register_pty_cleanup(self, process, master)

        output = read_until(master, b"[You]: ", 10)
        # Let the editor's keyboard protocol settle: an interrupt racing
        # the raw-mode switch can land as a plain key read instead.
        time.sleep(0.3)
        os.write(master, b"\x03")
        process.wait(timeout=10)
        output += self.drain_pty(master)
        self.assertIn(b"[landing]", output)
        self.assertIn(b"[bye]", output)
        self.assertNotIn(
            b"[You]: [landing]",
            output,
            "the landing report glued onto the idle prompt row",
        )

    def test_tty_backspace_removes_full_runes(self):
        endpoint = Endpoint([text_response("done")])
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
                "AI_TIMEOUT_SECONDS": "8",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = read_until(master, b"[You]: ", 10)
        os.write(master, "你好".encode())
        output += read_until(master, "你好".encode(), 5)
        os.write(master, b"\x7f")
        os.write(master, b"\r")
        output += read_until(master, b"[AI Response]", 10)
        # Same guard: /exit must land after the editor's keyboard
        # protocol is live, not in the canonical window before it; the
        # prompt may have ridden in the response chunk already.
        tail = output[output.rfind(b"[AI Response]"):]
        if b"[You]: " not in tail:
            output += read_until(master, b"[You]: ", 10)
        os.write(master, b"/exit\r")
        read_until(master, b"[bye]", 5)
        messages = endpoint.requests[0]["messages"]
        user = next(m for m in messages if m["role"] == "user")
        self.assertEqual(user["content"], "你")

    def test_tty_prompt_labels_are_colorized(self):
        endpoint = Endpoint([text_response("done")])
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
                "AI_TIMEOUT_SECONDS": "8",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "TERM": "xterm",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = read_until(master, b"[You]: ", 10)
        self.assertIn(b"\x1b[1;32m", output)
        os.write(master, b"hi\r")
        output += read_until(master, b"[AI Response]", 10)
        self.assertIn(b"\x1b[1;36m", output)
        # Status labels ride the magenta class: /undo prints one.
        os.write(master, b"/undo\r")
        output += read_until(master, b"[undo]", 10)
        self.assertIn(b"\x1b[1;35m", output)
        os.write(master, b"/exit\r")
        read_until(master, b"[bye]", 5)

    def test_tty_decision_prompts_take_answers_on_the_prompt_line(self):
        endpoint = Endpoint([tool_response("true"), text_response("done")])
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
                "AI_TIMEOUT_SECONDS": "8",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = read_until(master, b"[You]: ", 10)
        os.write(master, b"run command\r")
        output += read_until(master, b"[q]uit: ", 10)
        os.write(master, b"n\r")
        output += read_until(master, b"[AI Response]", 10)
        # Same guard: /exit must land after the editor's keyboard
        # protocol is live, not in the canonical window before it; the
        # prompt may have ridden in the response chunk already.
        tail = output[output.rfind(b"[AI Response]"):]
        if b"[You]: " not in tail:
            output += read_until(master, b"[You]: ", 10)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(b"[You]: run command", output)
        self.assertIn(b"[q]uit: n", output)
        self.assertNotIn(b"[q]uit: \r\n", output)

    def test_tty_editing_keys_move_and_kill_within_the_line(self):
        endpoint = Endpoint(
            [text_response("one"), text_response("two"), text_response("three")]
        )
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
                "AI_TIMEOUT_SECONDS": "8",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = read_until(master, b"[You]: ", 10)
        os.write(master, b"world")           # "world"
        os.write(master, b"\x01")            # C-A to the start
        os.write(master, b"hello ")          # insert mid-line -> "hello world"
        os.write(master, b"\x05")            # C-E to the end
        os.write(master, b"!")
        os.write(master, b"\r")
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"abc")
        os.write(master, b"\x02")            # C-B onto 'c'
        os.write(master, b"\x04")            # C-D deletes 'c' -> "ab"
        os.write(master, b"\r")
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"nope")
        os.write(master, b"\x01")            # C-A
        os.write(master, b"\x0b")            # C-K kills to the end -> ""
        os.write(master, b"ok")
        os.write(master, b"\r")
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        contents = [
            next(
                m["content"] for m in reversed(endpoint.requests[index]["messages"])
                if m["role"] == "user"
            )
            for index in range(3)
        ]
        self.assertEqual(contents[0], "hello world!")
        self.assertEqual(contents[1], "ab")
        self.assertEqual(contents[2], "ok")

    def test_tty_control_u_clears_all_multiline_input(self):
        endpoint = Endpoint([text_response("done")])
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
                "AI_TIMEOUT_SECONDS": "8",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = read_until(master, b"[You]: ", 10)
        os.write(master, b"first")
        os.write(master, b"\n")            # C-J starts a second line
        os.write(master, b"second")
        os.write(master, b"\x15")          # C-U clears every line like the TUI
        os.write(master, b"fresh")
        os.write(master, b"\r")
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(b"\x1b[A", output)   # continuation lines erased via cursor-up
        content = next(
            m["content"] for m in reversed(endpoint.requests[0]["messages"])
            if m["role"] == "user"
        )
        self.assertEqual(content, "fresh")

    def test_tty_control_p_n_move_between_input_lines(self):
        endpoint = Endpoint([text_response("one"), text_response("two")])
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
                "AI_TIMEOUT_SECONDS": "8",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = read_until(master, b"[You]: ", 10)
        os.write(master, b"one two")
        os.write(master, b"\n")            # C-J starts a second line
        os.write(master, b"three four")
        os.write(master, b"\x10")          # C-P up to line one (column clamps)
        os.write(master, b"\x7f")          # backspace trims "one two" -> "one tw"
        os.write(master, b"\x0e")          # C-N down, same column
        os.write(master, b"\x05")          # C-E to the end of the second line
        os.write(master, b"!")
        os.write(master, b"\r")
        # C-P reprints the "[You]: " prompt, so wait for the response marker.
        output += read_until(master, b"[AI Response]", 10)
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"aa")
        os.write(master, b"\n")            # C-J
        os.write(master, b"bb")
        os.write(master, b"\x10")          # C-P up, then C-J appends below "bb"
        os.write(master, b"\n")
        os.write(master, b"cc")
        os.write(master, b"\r")
        output += read_until(master, b"[AI Response]", 10)
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(b"\x1b[A", output)   # C-P stepped up a row
        self.assertIn(b"\x1b[B", output)   # C-N / C-J stepped down a row
        contents = [
            next(
                m["content"] for m in reversed(endpoint.requests[index]["messages"])
                if m["role"] == "user"
            )
            for index in range(2)
        ]
        self.assertEqual(contents[0], "one tw\nthree four!")
        self.assertEqual(contents[1], "aa\nbb\ncc")

    def test_tty_prompt_redraw_keeps_the_screen_clean(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for tty rendering")

        endpoint = Endpoint([text_response("ok")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tty-clean-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = self.child_env()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "5",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, EXECUTABLE,
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)

        def pane():
            time.sleep(0.3)
            return subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout

        time.sleep(1.0)
        subprocess.run(["tmux", "send-keys", "-t", server, "one two"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "C-j"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "three four"], check=True)
        screen = pane()
        self.assertEqual(screen.count("[You]:"), 1)
        self.assertIn("[...]: three four", screen)
        subprocess.run(["tmux", "send-keys", "-t", server, "C-p"], check=True)
        screen = pane()
        self.assertEqual(screen.count("[You]:"), 1)  # the reprint stays on its row
        self.assertIn("[...]: three four", screen)    # the second row is untouched
        subprocess.run(["tmux", "send-keys", "-t", server, "C-u"], check=True)
        screen = pane()
        self.assertEqual(screen.count("[You]:"), 1)
        self.assertNotIn("[...]:", screen)            # continuation row erased too
        subprocess.run(["tmux", "send-keys", "-t", server, "ok"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        time.sleep(2)
        self.assertIn("ok", pane())

    def test_new_command_clears_task_state(self):
        result, endpoint = self.run_agent(
            [
                task_state_response({"replace": [{"id": 1, "title": "Only step"}]}),
                text_response("a"),
                text_response("b"),
            ],
            "go\n\n/new\n\nagain\n\n/exit\n\n",
        )
        self.assertIn("[context reset]", result.stdout)
        self.assertIn("[Task state updated]:", result.stdout)
        self.assertNotIn("TASK STATE", json.dumps(endpoint.requests[2]["messages"]))

    def test_patch_worklog_rides_the_compaction_fold_request(self):
        # /compact folds the turns away, but the model's own edits ride
        # both the fold request and the pinned block after it.
        workspace = self.make_workspace({"app.txt": "alpha\nbeta\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "alpha\n"
            "=======\n"
            "ALPHA\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("search_replace", {"patch": patch}),
                text_response("answer-01"),
                text_response("answer-02"),
                text_response("folded patch state"),
                text_response("done"),
            ],
            "diagnose\n\nturn-02\n\n/compact\n\nturn-03\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
            timeout=30,
        )
        self.assertIn("[context] Compacted", result.stdout)
        summarize = self.summarize_request(endpoint)
        self.assertIsNotNone(summarize)
        # The worklog rides the fold request beside the folded fragments,
        # not in the standalone fold instruction.
        fold_text = "\n".join(
            message.get("content") or "" for message in summarize["messages"]
        )
        self.assertIn(
            "Patches already applied this session (your own edits):",
            fold_text,
        )
        self.assertIn("app.txt (1 hunk, first: ALPHA)", fold_text)
        block = None
        for request in endpoint.requests:
            candidate = self.pinned_patches(request)
            if candidate is not None:
                block = candidate
        self.assertIsNotNone(block)
        self.assertIn("app.txt (1 hunk, first: ALPHA)", block["content"])

    def test_read_ledger_survives_context_compaction(self):
        # /compact folds the turns away; the ledger block and a one-line
        # directive pointing the model at it ride the next request.
        workspace = self.make_workspace(
            {"notes.txt": "alpha\nbeta\n", "lines.txt": "one\ntwo\nthree\n"}
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"path": "notes.txt"}),
                named_tool_response(
                    "read_file", {"path": "lines.txt", "offset": 2, "limit": 2}
                ),
                text_response("answer-01"),
                text_response("answer-02"),
                text_response("folded ledger state"),
                text_response("done"),
            ],
            "diagnose\n\nturn-02\n\n/compact\n\nturn-03\n\n/exit\n\n",
            workspace=workspace,
            timeout=30,
        )
        self.assertIn("[context] Compacted", result.stdout)
        self.assertIn(
            "[context] The read ledger (2 entries) stays pinned across the fold.",
            result.stdout,
        )
        followup = endpoint.requests[-1]
        ledger = self.pinned_ledger(followup)
        self.assertIsNotNone(ledger)
        self.assertIn("notes.txt (full)", ledger["content"])
        self.assertIn("lines.txt (offset 2, limit 2)", ledger["content"])
        # The block rides after the pinned summary.
        summary = self.pinned_summary(followup)
        self.assertIsNotNone(summary)
        self.assertLess(
            followup["messages"].index(summary),
            followup["messages"].index(ledger),
        )
        # The fold directive rides the window as a user message.
        directives = [
            message["content"]
            for message in followup["messages"]
            if message.get("role") == "user"
            and (message.get("content") or "").startswith("SYSTEM NOTICE")
        ]
        self.assertEqual(
            directives,
            [
                "SYSTEM NOTICE: earlier conversation was compacted into the "
                "running summary. The [read this session] ledger pinned into "
                "every request is authoritative: do not re-read the files it "
                "lists - re-orient from the summary and the pinned task "
                "state, then continue the task."
            ],
        )

    def test_one_shot_exit_codes(self):
        process = subprocess.run(
            [EXECUTABLE, "--invalid"],
            input="",
            text=True,
            capture_output=True,
            timeout=5,
            env={"AI_API_URL": "http://127.0.0.1:1/v1", "PATH": os.environ["PATH"]},
        )
        self.assertEqual(process.returncode, 2)

        process = subprocess.run(
            [EXECUTABLE, "-e", "diagnose"],
            input="",
            text=True,
            capture_output=True,
            # Connection-refused retries back off 1s+2s+4s+8s before the
            # final failure, so this needs more than the 5s above.
            timeout=30,
            env={"AI_API_URL": "http://127.0.0.1:1/v1", "PATH": os.environ["PATH"]},
        )
        self.assertEqual(process.returncode, 1)

        with tempfile.TemporaryDirectory() as workspace:
            process = subprocess.run(
                [EXECUTABLE, "-f", os.path.join(workspace, "missing"), "-e", "diagnose"],
                input="",
                text=True,
                capture_output=True,
                timeout=30,
                env={"AI_API_URL": "http://127.0.0.1:1/v1", "PATH": os.environ["PATH"]},
            )
        self.assertEqual(process.returncode, 1)

    def test_one_shot_sigint_exit_code(self):
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        client = None

        def accept_client():
            nonlocal client
            client, _ = listener.accept()

        thread = threading.Thread(target=accept_client)
        thread.start()
        self.addCleanup(lambda: client.close() if client else None)
        self.addCleanup(listener.close)
        self.addCleanup(thread.join, timeout=2)
        with tempfile.TemporaryDirectory() as workspace:
            process = subprocess.Popen(
                [EXECUTABLE, "-e", "diagnose"],
                cwd=workspace,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                env={
                    "AI_API_URL": f"http://127.0.0.1:{listener.getsockname()[1]}/v1",
                    "PATH": os.environ["PATH"],
                },
            )
            register_reap_cleanup(self, process)
            deadline = time.monotonic() + 5
            while client is None and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertIsNotNone(client)
            time.sleep(0.1)
            process.send_signal(signal.SIGINT)
            output, _ = process.communicate(timeout=5)
        self.assertEqual(process.returncode, 130)
        self.assertIn("request interrupted", output)

    def test_one_shot_empty_final_response_exits_distinctly(self):
        # Exit-0-with-nothing is indistinguishable from success without
        # the transcript tail, so the empty one-shot ending prints the
        # fold count and exits 3, transcript intact for --continue.
        endpoint = Endpoint([text_response("")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        workspace = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, workspace, ignore_errors=True)
        process = subprocess.Popen(
            [EXECUTABLE, "-e", "diagnose", "-S", "empty-ending"],
            cwd=workspace,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env={
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
                "HOME": self.scratch_home(),
            },
        )
        register_reap_cleanup(self, process)
        output, _ = process.communicate(timeout=10)
        self.assertEqual(process.returncode, 3)
        self.assertIn(
            "error: empty final response, compacted ×0: the context is likely exhausted",
            output,
        )
        # The session survives the empty ending: --continue picks it up
        # and the conversation goes on.
        result, _ = self.run_agent(
            [text_response("resumed answer")],
            "follow up\n\n/exit\n\n",
            cwd=workspace,
            flags=("--continue",),
        )
        self.assertIn("[session] resumed", result.stdout)
        self.assertIn("resumed answer", result.stdout)
        self.assertNotIn("error: empty final response", result.stdout)

    def test_resume_sends_placeholder_results_for_dangling_tool_calls(self):
        # A run that dies mid-round leaves its trailing tool calls
        # unanswered, and replaying that shape verbatim is what a strict
        # endpoint rejects. The resumed run's first request carries one
        # placeholder tool result per unanswered call id, so the round
        # completes like any other.
        with tempfile.TemporaryDirectory() as workspace:
            path = os.path.join(workspace, "custom.jsonl")
            with open(path, "w", encoding="utf-8") as handle:
                handle.write(
                    '{"role":"user","content":"diagnose"}\n'
                    '{"role":"assistant","content":null,"tool_calls":[{"id":"c1",'
                    '"type":"function","function":{"name":"run_terminal_command",'
                    '"arguments":"{\\"command\\":\\"ls\\"}"}},{"id":"c2",'
                    '"type":"function","function":{"name":"read_file",'
                    '"arguments":"{\\"path\\":\\"notes.txt\\"}"}}]}\n'
                )
            result, endpoint = self.run_agent(
                [text_response("resumed answer")],
                "follow up\n\n/exit\n\n",
                cwd=workspace,
                flags=("--resume", "custom.jsonl"),
            )
            self.assertIn(
                "[session] resumed 2 messages from custom.jsonl", result.stdout
            )
            self.assertIn(
                "[session] transcript ended mid-round: 2 unanswered tool calls"
                " got placeholder results",
                result.stdout,
            )
            self.assertIn("resumed answer", result.stdout)
            messages = endpoint.requests[0]["messages"]
            assistant = next(m for m in messages if m.get("tool_calls"))
            ids = {call["id"] for call in assistant["tool_calls"]}
            self.assertEqual(ids, {"c1", "c2"})
            results = [m for m in messages if m.get("role") == "tool"]
            self.assertEqual({m["tool_call_id"] for m in results}, ids)
            for message in results:
                self.assertIn(
                    "ended before this call result arrived", message["content"]
                )
                self.assertLess(
                    messages.index(assistant), messages.index(message)
                )

    def test_one_shot_empty_final_response_after_tool_round(self):
        # The round-loop return site carries the same status: the run
        # ends empty after tool work, not only on the first response.
        endpoint = Endpoint([tool_response("printf 'worked\\n'"), text_response("")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        with tempfile.TemporaryDirectory() as workspace:
            process = subprocess.Popen(
                [EXECUTABLE, "--full-access", "-e", "diagnose"],
                cwd=workspace,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                env={
                    "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                    "AI_TIMEOUT_SECONDS": "2",
                    "AI_COMMAND_TIMEOUT_SECONDS": "2",
                    "PATH": os.environ["PATH"],
                    "HOME": self.scratch_home(),
                },
            )
            register_reap_cleanup(self, process)
            output, _ = process.communicate(timeout=10)
        self.assertEqual(process.returncode, 3)
        self.assertIn("worked", output)
        self.assertIn(
            "error: empty final response, compacted ×0: the context is likely exhausted",
            output,
        )

    def test_one_shot_nonempty_final_response_exits_zero(self):
        result, endpoint = self.run_agent(
            [tool_response("printf 'fine\\n'"), text_response("done")],
            full_access=True,
            exec_prompt="diagnose",
        )
        self.assertIn("fine", result.stdout)
        self.assertIn("done", result.stdout)
        self.assertNotIn("empty final response", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)

    def test_interactive_empty_response_stays_interactive(self):
        # A human is watching, so interactive keeps the placeholder and
        # the re-prompt; only the one-shot exit path changes.
        result, endpoint = self.run_agent(
            [text_response("")],
            "go\n\n/exit\n\n",
        )
        self.assertIn("(empty response)", result.stdout)
        self.assertNotIn("error: empty final response", result.stdout)
        self.assertEqual(len(endpoint.requests), 1)

    def test_folds_then_a_good_final_response_exit_zero(self):
        # Folds alone are not failure: only the empty ending exits 3. The
        # ask_user addenda add two boot messages, so the window fills one
        # round sooner: ten tool rounds reach the fold.
        responses = [tool_response("true") for _ in range(10)]
        responses.append(text_response("running summary of the diagnosis"))
        responses.append(text_response("done"))
        result, _ = self.run_agent(
            responses,
            full_access=True,
            exec_prompt="diagnose",
            timeout=60,
        )
        self.assertIn("done", result.stdout)
        self.assertIn(", compacted ×1", result.stdout)
        self.assertNotIn("error: empty final response", result.stdout)

    def test_usage_stats_printed_at_interactive_exit(self):
        result, _ = self.run_agent(
            [text_response("ok", prompt_tokens=12400, completion_tokens=3100)],
            "go\n\n/exit\n\n",
        )
        self.assertIn(
            "[usage] tokens: 12.4k in / 3.1k out, 1 rounds, context 12.4k",
            result.stdout,
        )

    def test_usage_stats_survive_new_conversation(self):
        result, _ = self.run_agent(
            [text_response("a", 1000, 10), text_response("b", 1100, 20)],
            "go\n\n/new\n\nagain\n\n/exit\n\n",
        )
        self.assertIn(
            "[usage] tokens: 2.1k in / 30 out, 2 rounds, context 1.1k",
            result.stdout,
        )

    def test_usage_stats_printed_after_each_one_shot_round(self):
        result, _ = self.run_agent(
            [tool_response("printf 'x\\n'"), text_response("done", 500, 25)],
            full_access=True,
            exec_prompt="do",
        )
        self.assertIn(
            "[usage] tokens: 0 in / 0 out, 1 rounds, context 0", result.stdout
        )
        self.assertIn(
            "[usage] tokens: 500 in / 25 out, 2 rounds, context 500",
            result.stdout,
        )

    def test_one_shot_mode_notice_in_system_messages(self):
        _, endpoint = self.run_agent(
            [text_response("done")],
            full_access=True,
            exec_prompt="diagnose",
        )
        system_texts = [
            message["content"]
            for message in endpoint.requests[0]["messages"]
            if message["role"] == "system"
        ]
        # The model must know there is no second turn, so it settles
        # questions itself instead of stranding the run.
        self.assertTrue(any("One-shot mode" in text for text in system_texts))

        _, endpoint = self.run_agent(
            [text_response("ok")],
            "go\n\n/exit\n\n",
        )
        system_texts = [
            message["content"]
            for message in endpoint.requests[0]["messages"]
            if message["role"] == "system"
        ]
        self.assertFalse(any("One-shot mode" in text for text in system_texts))

    def test_tty_usage_line_starts_after_interrupt(self):
        endpoint = Endpoint([text_response("ok", 100, 10)])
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
                "AI_TIMEOUT_SECONDS": "8",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = read_until(master, b"[You]: ", 10)
        os.write(master, b"hi\r")
        output += read_until(master, b"[You]: ", 10)
        process.send_signal(signal.SIGINT)
        output += read_until(master, b"[bye]", 5)
        self.assertIn(b"[usage] tokens: 100 in / 10 out, 1 rounds, context 100", output)
        self.assertNotIn(b"[You]: [usage]", output)

    def run_interruptible_tty_agent(self, endpoint, arguments):
        # Shared spawn for the ESC-interrupt tests: an agent on a pty
        # against a delayed endpoint, so a request is reliably in flight
        # when the test writes to the master.
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE] + arguments,
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "8",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)
        register_pty_cleanup(self, process, master)
        return process, master

    def test_tty_esc_interrupts_request_and_keeps_session(self):
        # ESC during a request unwinds it with the same [request
        # interrupted] line a SIGINT prints, but the session stays: the
        # prompt returns and the next turn answers.
        endpoint = Endpoint([text_response("done"), text_response("after")], delay=3)
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        process, master = self.run_interruptible_tty_agent(endpoint, [])
        output = read_until(master, b"[You]: ", 10)
        os.write(master, b"hi\r")
        time.sleep(1)  # the request is in flight against the 3s delay
        os.write(master, b"\x1b")
        output += read_until(master, b"[request interrupted]", 10)
        self.assertIn(b"[request interrupted]", output)
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"again\r")
        output += read_until(master, b"after", 20)
        self.assertIn(b"after", output, f"session did not survive the interrupt:\n{output.decode(errors='replace')}")
        # /exit must land after the editor's keyboard protocol is live:
        # keystrokes that arrive in the canonical window between the
        # response and the editor's raw mode get ICRNL-translated, so
        # Enter reads as C-J and the prompt stalls on a continuation
        # line. The prompt may have ridden in the response chunk already.
        tail = output[output.rfind(b"after"):]
        if b"[You]: " not in tail:
            output += read_until(master, b"[You]: ", 10)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 10)
        self.assertIn(b"[bye]", output)
        process.wait(timeout=5)

    def test_tty_esc_during_btw_cancels_the_side_question(self):
        # /btw rides the same interrupt plumbing as a main request: ESC
        # cancels the in-flight side question, the session survives, and
        # the next turn answers from the untouched main history.
        endpoint = Endpoint([text_response("unused"), text_response("after")], delay=3)
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        process, master = self.run_interruptible_tty_agent(endpoint, [])
        output = read_until(master, b"[You]: ", 10)
        os.write(master, b"/btw side question\r")
        time.sleep(1)  # the side request is in flight against the 3s delay
        os.write(master, b"\x1b")
        output += read_until(master, b"[btw] cancelled", 10)
        self.assertIn(b"[btw] cancelled", output)
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"again\r")
        output += read_until(master, b"after", 20)
        self.assertIn(
            b"after",
            output,
            f"session did not survive the cancel:\n{output.decode(errors='replace')}",
        )
        # Same guard as the interrupt test: /exit must land after the
        # editor's keyboard protocol is live, not in the canonical window.
        tail = output[output.rfind(b"after"):]
        if b"[You]: " not in tail:
            output += read_until(master, b"[You]: ", 10)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 10)
        self.assertIn(b"[bye]", output)
        process.wait(timeout=5)

    def test_tty_arrow_key_during_request_does_not_interrupt(self):
        # Arrow keys are escape sequences: the disambiguation window must
        # read the whole sequence and drop it, not treat the leading ESC
        # as the interrupt gesture.
        endpoint = Endpoint([text_response("done")], delay=3)
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        process, master = self.run_interruptible_tty_agent(endpoint, [])
        output = read_until(master, b"[You]: ", 10)
        os.write(master, b"hi\r")
        time.sleep(1)
        os.write(master, b"\x1b[D")  # left arrow
        output += read_until(master, b"done", 15)
        self.assertIn(b"done", output, f"arrow key derailed the request:\n{output.decode(errors='replace')}")
        self.assertNotIn(b"[request interrupted]", output)
        process.terminate()
        process.wait(timeout=5)

    def test_one_shot_esc_exit_code(self):
        # A one-shot run has no next turn to keep, so ESC ends it with the
        # cancelled status, like a SIGINT would.
        endpoint = Endpoint([text_response("done")], delay=3)
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        process, master = self.run_interruptible_tty_agent(endpoint, ["-e", "diagnose"])
        time.sleep(1)  # the single request is in flight
        os.write(master, b"\x1b")
        output = read_until(master, b"[request interrupted]", 10)
        self.assertIn(b"[request interrupted]", output)
        process.wait(timeout=10)
        self.assertEqual(process.returncode, 130)

    def test_endpoint_http_error_keeps_agent_alive(self):
        result, endpoint = self.run_agent(
            [
                b"HTTP/1.1 400 Bad Request\r\n"
                b"Content-Length: 0\r\n"
                b"Connection: close\r\n\r\n",
                text_response("second ok"),
            ],
            "first\n\nsecond\n\n/exit\n\n",
        )
        self.assertIn("AI endpoint returned HTTP 400", result.stdout)
        # The failed round kills only that round; the next turn still runs.
        self.assertIn("second ok", result.stdout)
        self.assertIn("[bye]", result.stdout)
        self.assertGreaterEqual(len(endpoint.requests), 1)

    def test_endpoint_http_error_reports_detail(self):
        body = json.dumps(
            {"error": {"code": "1214", "message": "messages 参数非法"}}
        ).encode()
        result, endpoint = self.run_agent(
            [
                b"HTTP/1.1 400 Bad Request\r\n"
                b"Content-Type: application/json\r\n"
                b"Content-Length: %d\r\n" % len(body)
                + b"Connection: close\r\n\r\n"
                + body,
                text_response("recovered"),
            ],
            "first\n\nsecond\n\n/exit\n\n",
        )
        self.assertIn("AI endpoint returned HTTP 400: messages 参数非法", result.stdout)
        self.assertIn("recovered", result.stdout)
        self.assertIn("[bye]", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)

    def test_hostname_endpoint_url_resolves(self):
        result, endpoint = self.run_agent(
            [text_response("hello over a hostname")],
            "go\n\n/exit\n\n",
            url_host="localhost",
        )
        self.assertIn("hello over a hostname", result.stdout)
        self.assertEqual(len(endpoint.requests), 1)

    def test_unresolvable_endpoint_host_fails_without_retry(self):
        # DNS labels are capped at 63 bytes, so a 64-character label fails
        # inside getaddrinfo before any query is sent: the agent sees the
        # same non-retryable EAI_NONAME whether the network is up or down.
        # A well-formed but nonexistent host only fails that way when the
        # resolver answers — offline the query times out, the resolver
        # reports EAI_AGAIN, and the agent rightly works the reconnect
        # ladder past this run's timeout.
        unresolvable = "n" * 64
        result, _ = self.run_agent(
            [],
            "go\n\n/exit\n\n",
            extra_env={
                "AI_API_URL": f"http://{unresolvable}.invalid:8090/v1/chat/completions"
            },
        )
        self.assertEqual(
            result.stdout.count(f"error: resolve {unresolvable}.invalid"), 1
        )
        self.assertNotIn("[retrying", result.stdout)
        self.assertNotIn("[reconnecting", result.stdout)
        self.assertIn("[bye]", result.stdout)

    def test_http_429_is_retried_with_retry_after(self):
        result, endpoint = self.run_agent(
            [
                b"HTTP/1.1 429 Too Many Requests\r\n"
                b"Retry-After: 2\r\n"
                b"Content-Length: 0\r\n"
                b"Connection: close\r\n\r\n",
                text_response("recovered"),
            ],
            "go\n\n/exit\n\n",
        )
        self.assertIn("AI endpoint returned HTTP 429", result.stdout)
        self.assertIn("[retrying in 2s (attempt 2/5)]", result.stdout)
        self.assertIn("recovered", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)
        self.assertEqual(endpoint.requests[0], endpoint.requests[1])

    def test_http_500_is_retried_until_exhausted(self):
        refused = (
            b"HTTP/1.1 500 Internal Server Error\r\n"
            b"Content-Length: 0\r\n"
            b"Connection: close\r\n\r\n"
        )
        result, endpoint = self.run_agent(
            [refused] * 5,
            "go\n\n/exit\n\n",
            timeout=40,
        )
        self.assertIn("AI endpoint returned HTTP 500", result.stdout)
        self.assertIn("[retrying in 1s (attempt 2/5)]", result.stdout)
        self.assertIn("[retrying in 2s (attempt 3/5)]", result.stdout)
        self.assertIn("[retrying in 4s (attempt 4/5)]", result.stdout)
        self.assertIn("[retrying in 8s (attempt 5/5)]", result.stdout)
        self.assertNotIn("attempt 6/5", result.stdout)
        self.assertEqual(len(endpoint.requests), 5)

    def test_empty_stream_is_retried(self):
        empty = (
            b"HTTP/1.1 200 OK\r\n"
            b"Content-Type: text/event-stream\r\n"
            b"Connection: close\r\n\r\n"
        )
        result, endpoint = self.run_agent(
            [empty, sse_response(["recovered"])],
            "go\n\n/exit\n\n",
        )
        # A recovered retry shows only the notice; the reason line waits
        # for a final failure.
        self.assertNotIn("AI stream ended without content", result.stdout)
        self.assertNotIn("Protocol error", result.stdout)
        self.assertIn("[retrying in 1s (attempt 2/5)]", result.stdout)
        self.assertIn("recovered", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)
        self.assertEqual(endpoint.requests[0], endpoint.requests[1])

    def test_empty_stream_retries_until_exhausted(self):
        empty = (
            b"HTTP/1.1 200 OK\r\n"
            b"Content-Type: text/event-stream\r\n"
            b"Connection: close\r\n\r\n"
        )
        result, endpoint = self.run_agent(
            [empty] * 5,
            "go\n\n/exit\n\n",
            timeout=40,
        )
        # Silent while retrying; the reason surfaces once, on giving up.
        self.assertEqual(result.stdout.count("AI stream ended without content"), 1)
        self.assertNotIn("Protocol error", result.stdout)
        self.assertIn("[retrying in 8s (attempt 5/5)]", result.stdout)
        self.assertNotIn("attempt 6/5", result.stdout)
        self.assertEqual(len(endpoint.requests), 5)
        self.assertIn("[bye]", result.stdout)

    def test_receive_stall_is_retried(self):
        # The receive stall that killed the add-auto-memory and
        # split-tests runs: the endpoint takes the request, then falls
        # silent past the quiet-period deadline with nothing on screen.
        # A stall is a flake, not a dead endpoint, so it gets the retry
        # treatment a refused connection already gets.
        stall = SlowResponse([("late\n", 5)])
        result, endpoint = self.run_agent(
            [stall, text_response("recovered")],
            "",
            exec_prompt="diagnose",
            timeout=30,
        )
        # A recovered retry shows only the notice; the reason line never
        # lands because the run survived.
        self.assertIn("[retrying in 1s (attempt 2/5)]", result.stdout)
        # The stall is a server-side silence, not the network being down:
        # the notice says retrying, not reconnecting.
        self.assertNotIn("[reconnecting", result.stdout)
        self.assertIn("recovered", result.stdout)
        self.assertNotIn("timed out", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)
        self.assertEqual(endpoint.requests[0], endpoint.requests[1])

    def test_receive_stall_retries_until_exhausted(self):
        # Stall on every attempt: the budget spends, the reason surfaces
        # once after the final attempt, and the one-shot dies at 124.
        stall = SlowResponse([("late\n", 5)])
        endpoint = Endpoint([stall] * 5)
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        with tempfile.TemporaryDirectory() as workspace:
            process = subprocess.Popen(
                [EXECUTABLE, "-e", "diagnose"],
                cwd=workspace,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                env={
                    "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                    "AI_TIMEOUT_SECONDS": "2",
                    "AI_COMMAND_TIMEOUT_SECONDS": "2",
                    "HOME": self.scratch_home(),
                    "PATH": os.environ["PATH"],
                },
            )
            register_reap_cleanup(self, process)
            output, _ = process.communicate(timeout=45)
        self.assertEqual(process.returncode, 124)
        # Silent while retrying; the reason surfaces once, on giving up,
        # after the final attempt's notice.
        self.assertEqual(output.count("error: receive response"), 1)
        # glibc says "Connection timed out", musl "Operation timed out".
        self.assertIn("timed out", output)
        self.assertIn("[retrying in 8s (attempt 5/5)]", output)
        self.assertNotIn("attempt 6/5", output)
        self.assertGreater(
            output.find("error: receive response"),
            output.find("[retrying in 8s (attempt 5/5)]"),
        )
        self.assertEqual(len(endpoint.requests), 5)

    def test_receive_stall_after_content_is_not_replayed(self):
        # A stall with output already on screen outranks the retry: the
        # never-replay rule holds for this retry exactly as it does for
        # the EPROTO retry, and the run dies at 124 immediately.
        class StallAfterContent(SlowResponse):
            # One content delta prints, then the stream holds silent
            # past the quiet-period deadline.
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
                        {"choices": [{"index": 0, "delta": {"content": "partial"}}]},
                        separators=(",", ":"),
                    )
                    + "\n\n"
                ).encode()
                client.sendall(f"{len(piece):x}".encode() + b"\r\n" + piece + b"\r\n")
                time.sleep(5)

        endpoint = Endpoint([StallAfterContent([("late\n", 0)])])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        with tempfile.TemporaryDirectory() as workspace:
            process = subprocess.Popen(
                [EXECUTABLE, "-e", "diagnose"],
                cwd=workspace,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                env={
                    "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                    "AI_TIMEOUT_SECONDS": "2",
                    "AI_COMMAND_TIMEOUT_SECONDS": "2",
                    "HOME": self.scratch_home(),
                    "PATH": os.environ["PATH"],
                },
            )
            register_reap_cleanup(self, process)
            output, _ = process.communicate(timeout=30)
        self.assertEqual(process.returncode, 124)
        # The partial answer printed before the stall, then the reason —
        # with no retry notice and no second request.
        self.assertIn("partial", output)
        self.assertEqual(output.count("error: receive response"), 1)
        self.assertIn("timed out", output)
        self.assertNotIn("retrying", output)
        self.assertEqual(len(endpoint.requests), 1)

    def test_receive_stall_recovery_in_interactive_round(self):
        # The same stall-then-answer shape in the REPL: the round
        # retries, the answer lands, and the conversation keeps going.
        stall = SlowResponse([("late\n", 5)])
        result, endpoint = self.run_agent(
            [stall, text_response("recovered"), text_response("second round")],
            "go\n\nmore\n\n/exit\n\n",
            timeout=30,
        )
        self.assertIn("[retrying in 1s (attempt 2/5)]", result.stdout)
        self.assertIn("recovered", result.stdout)
        self.assertIn("second round", result.stdout)
        self.assertIn("[bye]", result.stdout)
        self.assertEqual(len(endpoint.requests), 3)
        self.assertEqual(endpoint.requests[0], endpoint.requests[1])

    def test_http_400_is_not_retried(self):
        result, endpoint = self.run_agent(
            [
                b"HTTP/1.1 400 Bad Request\r\n"
                b"Content-Length: 0\r\n"
                b"Connection: close\r\n\r\n",
                text_response("recovered"),
            ],
            "first\n\nsecond\n\n/exit\n\n",
        )
        self.assertIn("AI endpoint returned HTTP 400", result.stdout)
        self.assertNotIn("retrying", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)

    def test_connection_refused_is_retried(self):
        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
        probe.close()
        process = subprocess.run(
            [EXECUTABLE, "-e", "diagnose"],
            input="",
            text=True,
            capture_output=True,
            timeout=30,
            env={
                "AI_API_URL": f"http://127.0.0.1:{port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            },
        )
        self.assertEqual(process.returncode, 1)
        combined = process.stdout + process.stderr
        # A refused connection is the network being down, so the retry
        # notice names it a reconnect, not a server-side retry.
        self.assertIn("[reconnecting in 1s (attempt 2/5)]", combined)
        self.assertIn("[reconnecting in 8s (attempt 5/5)]", combined)
        self.assertNotIn("[retrying", combined)
        self.assertIn("connect", combined)

    def test_context_compaction_keeps_a_user_message(self):
        # MAX_MESSAGES forces a fold while the single user prompt is still
        # the only user message; every request must keep one. The ask_user
        # addenda add two boot messages beside the system prompt, so the
        # prompt plus ten tool rounds fills the window and the tool reply
        # of round ten triggers the fold.
        responses = [tool_response("true") for _ in range(10)]
        responses.append(text_response("running summary of the diagnosis"))
        responses.append(text_response("done"))
        result, endpoint = self.run_agent(
            responses,
            full_access=True,
            exec_prompt="diagnose",
            timeout=60,
        )
        self.assertIn("done", result.stdout)
        self.assertIn("[context] Compacted 2 message(s)", result.stdout)
        self.assertIn(", compacted ×1", result.stdout)
        self.assertEqual(len(endpoint.requests), 12)
        for request in endpoint.requests:
            roles = [message["role"] for message in request["messages"]]
            self.assertIn("user", roles)
            for index, message in enumerate(request["messages"]):
                if message.get("role") != "tool":
                    continue
                previous = request["messages"][index - 1]
                self.assertIn("tool_calls", previous)
                ids = {call["id"] for call in previous["tool_calls"]}
                self.assertIn(message["tool_call_id"], ids)

    def summarize_request(self, endpoint):
        for request in endpoint.requests:
            messages = request.get("messages", [])
            if (
                messages
                and messages[0]["role"] == "system"
                and "running summary" in messages[0]["content"]
            ):
                return request
        return None

    def test_auto_compaction_folds_oldest_turn_into_summary(self):
        responses = [text_response(f"answer-{index:02d}") for index in range(1, 12)]
        responses.append(text_response("folded everything so far"))
        responses.append(text_response("answer-12"))
        responses.append(text_response("answer-13"))
        stdin = "".join(f"turn-{index:02d}\n\n" for index in range(1, 14)) + "/exit\n\n"
        result, endpoint = self.run_agent(responses, stdin, timeout=30)
        self.assertIn("[context] Compacted 1 message(s)", result.stdout)
        # The summarize request is buffered and single-shot.
        summarize = self.summarize_request(endpoint)
        self.assertIsNotNone(summarize)
        self.assertNotIn("stream", summarize)
        payload = summarize["messages"][1]["content"]
        self.assertIn("Existing summary:\n(none)", payload)
        self.assertIn("turn-01", payload)
        # The fold is pinned as a system message in the next chat request.
        followup = endpoint.requests[-1]
        pinned = self.pinned_summary(followup)
        self.assertIsNotNone(pinned)
        self.assertIn("folded everything so far", pinned["content"])
        contents = [m.get("content") or "" for m in followup["messages"]]
        self.assertNotIn("turn-01", contents)
        self.assertIn("turn-03", contents)
        self.assertIn("turn-12", contents)
        self.assertIn(", compacted ×1", result.stdout)

    def test_auto_compaction_is_rate_limited(self):
        responses = [text_response(f"answer-{index:02d}") for index in range(1, 12)]
        responses.append(text_response("folded everything so far"))
        responses.extend(text_response(f"answer-{index:02d}") for index in range(12, 14))
        stdin = "".join(f"turn-{index:02d}\n\n" for index in range(1, 14)) + "/exit\n\n"
        result, endpoint = self.run_agent(responses, stdin, timeout=30)
        self.assertEqual(result.stdout.count("[context] Compacted"), 1)
        # Overflows within the rate-limit window drop instead of
        # re-querying the endpoint for a fresh fold.
        summarize_count = sum(
            1
            for request in endpoint.requests
            if request.get("messages")
            and request["messages"][0]["role"] == "system"
            and "running summary" in request["messages"][0]["content"]
        )
        self.assertEqual(summarize_count, 1)
        # One notice per overflow episode: the window degrades
        # one-message-per-add after the fold, and every squeeze in that
        # episode stays silent after the first.
        self.assertEqual(
            result.stdout.count("[context] Dropped the oldest non-system message."), 1
        )
        self.assertIn(", compacted ×1", result.stdout)
        followup = endpoint.requests[-1]
        self.assertIsNotNone(self.pinned_summary(followup))
        contents = [m.get("content") or "" for m in followup["messages"]]
        self.assertNotIn("turn-01", contents)
        self.assertNotIn("turn-02", contents)
        self.assertIn("turn-03", contents)

    def test_treadmill_notice_fires_when_window_losses_recur(self):
        # A fold followed by a drop only a round later: the window is
        # being lost faster than the folds free it. The notice says so
        # exactly once, as a pinned user message exactly one request
        # carries - no window slot is spent, so the fold and drop
        # arithmetic that triggered it is untouched: the fold still
        # folds, the drop still drops.
        responses = [
            tool_response(f"printf round-{index:02d}", call_id=f"call-{index:02d}")
            for index in range(1, 17)
        ]
        responses.append(text_response("done"))
        result, endpoint = self.run_agent(
            responses,
            "go\n\n/exit\n\n",
            full_access=True,
            # The ladder is advisory only: its nudges never bound the
            # turn, so the fold-and-drop arithmetic this test pins runs
            # on the plain budget to the model's own text end.
            extra_env={"AI_WRAPUP_ROUNDS": "0"},
            tool_rounds="40",
            summarize_response=text_response("folded summary"),
            timeout=90,
        )
        self.assertIn("[context] Compacted", result.stdout)
        # The successful fold closes the first drop-notice episode, so the
        # post-fold drop opens a second one and speaks again: two episodes,
        # two notices - never once per dropped message.
        self.assertEqual(
            result.stdout.count("[context] Dropped the oldest non-system message."), 2
        )
        self.assertIn("[treadmill notice sent]", result.stdout)
        self.assertEqual(result.stdout.count("[treadmill notice sent]"), 1)
        carrying = [
            request
            for request in endpoint.requests
            if any(
                message.get("role") == "user"
                and (message.get("content") or "").startswith("SYSTEM NOTICE")
                and "treadmill" in (message.get("content") or "")
                for message in request["messages"]
            )
        ]
        self.assertEqual(len(carrying), 1)

    def test_treadmill_notice_ignores_a_manual_compact(self):
        # A manual /compact folds on purpose - pacing, not a window loss -
        # so it never counts toward the recurrence the notice names.
        result, endpoint = self.run_agent(
            [
                text_response("answer-01"),
                text_response("answer-02"),
                text_response("folded: goal and decisions"),
                text_response("answer-03"),
            ],
            "turn-01\n\nturn-02\n\n/compact\n\nturn-03\n\n/exit\n\n",
            timeout=30,
        )
        self.assertIn("[context] Compacted 2 message(s)", result.stdout)
        self.assertNotIn("[treadmill notice sent]", result.stdout)
        self.assertFalse(
            any(
                (message.get("content") or "").startswith("SYSTEM NOTICE")
                and "treadmill" in (message.get("content") or "")
                for request in endpoint.requests
                for message in request["messages"]
            )
        )

    def test_auto_compaction_fold_is_announced_and_marked(self):
        # The fold's summarize round trip used to block silently between
        # requests: no working indicator, no interrupt, just a stuck
        # prompt until the reply landed. The fold now says so before its
        # request runs, and the request markers that bracket a model round
        # bracket it too — what the TUI turns into its working border and
        # what keeps the ESC gesture live.
        responses = [text_response(f"answer-{index:02d}") for index in range(1, 12)]
        responses.append(text_response("folded everything so far"))
        responses.extend(text_response(f"answer-{index:02d}") for index in range(12, 14))
        stdin = "".join(f"turn-{index:02d}\n\n" for index in range(1, 14)) + "/exit\n\n"
        result, endpoint = self.run_agent(responses, stdin, timeout=30)
        folding = result.stdout.index("[context] Folding")
        compacted = result.stdout.index("[context] Compacted")
        self.assertLess(folding, compacted)
        window = result.stdout[folding:compacted]
        # The fold runs between the turn's rounds, so the banner keeps the
        # round/wrap-up segments: a mature session folds before nearly
        # every request, and a banner that went roundless mid-turn would
        # blank the working indicators for most of the wait time.
        self.assertIn("[AI request active, round 1/128, patch 0]", window)
        self.assertIn("[AI request inactive]", window)
        # The fold lands between one response's stream and the reprint
        # check, so the response that triggered it must still print
        # exactly once.
        for index in range(1, 14):
            self.assertLessEqual(result.stdout.count(f"answer-{index:02d}"), 1)

    def test_auto_compaction_fold_keeps_the_midturn_round(self):
        # The fold that lands between rounds k and k+1 of one long turn is
        # the case the working indicators exist for: the banner — and the
        # TUI border that parses it — must keep the round segments through
        # the fold's wait, not reset to a roundless wait that reads as if
        # the round info had been lost (this is what a full window does
        # for the rest of the turn, one fold before nearly every request).
        responses = [tool_response(f"echo round-{index}", call_id=f"call-{index}")
                     for index in range(1, 13)]
        responses.append(text_response("done"))
        result, endpoint = self.run_agent(
            responses, "go\n\n/exit\n\n", full_access=True, timeout=90,
            summarize_response=text_response("folded summary"))
        self.assertIn("[context] Folding", result.stdout)
        self.assertIn("[context] Compacted", result.stdout)
        folding = result.stdout.index("[context] Folding")
        compacted = result.stdout.index("[context] Compacted")
        window = result.stdout[folding:compacted]
        self.assertIn("[AI request active, round 11/128, patch 0]", window)
        self.assertIn("[AI request inactive]", window)
        self.assertIn("done", result.stdout)

    def test_esc_during_compaction_fold_keeps_the_session(self):
        # ESC is the interrupt gesture while the agent is busy, and a
        # running fold now counts as busy. ESC unwinds it, the window is
        # left un-folded (an explicit /compact that fails never prunes on
        # its own), and the spent interrupt must not leak to the idle
        # prompt, where it would read as Ctrl+C and end the run instead
        # of keeping the session alive.
        endpoint = Endpoint(
            [
                text_response("turn-one-done"),
                text_response("turn-two-done"),
                text_response("turn-three-done"),
            ],
            summarize_response=text_response("folded-state"),
            summarize_delay=8,
        )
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
        os.write(master, b"alpha\r")
        output += read_until(master, b"turn-one-done", 10)
        output += read_until(master, b"[You]: ", 5)
        os.write(master, b"beta\r")
        output += read_until(master, b"turn-two-done", 10)
        output += read_until(master, b"[You]: ", 5)
        os.write(master, b"/compact\r")
        output += read_until(master, b"[context] Folding 2 message(s)", 10)
        # The fold hangs on its delayed summarize reply: ESC unwinds it.
        os.write(master, b"\x1b")
        output += read_until(master, b"[request interrupted]", 10)
        # The next prompt is still served and answered: the session
        # survived the interrupt the fold consumed.
        output += read_until(master, b"[You]: ", 5)
        os.write(master, b"gamma\r")
        output += read_until(master, b"turn-three-done", 10)
        # Same guard: /exit must land after the editor's keyboard
        # protocol is live, not in the canonical window before it; the
        # prompt may have ridden in the response chunk already.
        tail = output[output.rfind(b"turn-three-done"):]
        if b"[You]: " not in tail:
            output += read_until(master, b"[You]: ", 10)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(b"[context] Folding 2 message(s)", output)
        self.assertIn(b"[request interrupted]", output)
        self.assertNotIn(b"[context] Compacted", output)
        self.assertIn(b"turn-three-done", output)

    def test_compaction_failure_falls_back_to_plain_drop(self):
        responses = [text_response(f"answer-{index:02d}") for index in range(1, 12)]
        responses.append(text_response(""))  # broken summarize reply
        responses.extend(text_response(f"answer-{index:02d}") for index in range(12, 14))
        stdin = "".join(f"turn-{index:02d}\n\n" for index in range(1, 14)) + "/exit\n\n"
        result, endpoint = self.run_agent(responses, stdin, timeout=30)
        self.assertNotIn("[context] Compacted", result.stdout)
        self.assertEqual(
            result.stdout.count("[context] Dropped the oldest non-system message."), 1
        )
        self.assertIn("answer-13", result.stdout)
        followup = endpoint.requests[-1]
        self.assertIsNone(self.pinned_summary(followup))
        contents = [m.get("content") or "" for m in followup["messages"]]
        self.assertNotIn("turn-01", contents)
        self.assertIn("turn-03", contents)
        self.assertNotIn(", compacted", result.stdout)

    def test_drop_notice_coalesces_across_sustained_overflow(self):
        # The broken summarize reply leaves the window saturated, so every
        # later add drops one more message. The notice speaks once for the
        # whole episode, not once per drop.
        responses = [text_response(f"answer-{index:02d}") for index in range(1, 17)]
        stdin = "".join(f"turn-{index:02d}\n\n" for index in range(1, 17)) + "/exit\n\n"
        result, endpoint = self.run_agent(
            responses,
            stdin,
            summarize_response=text_response(""),  # every fold fails
            timeout=90,
        )
        self.assertNotIn("[context] Compacted", result.stdout)
        self.assertEqual(
            result.stdout.count("[context] Dropped the oldest non-system message."), 1
        )
        self.assertIn("answer-16", result.stdout)
        followup = endpoint.requests[-1]
        contents = [m.get("content") or "" for m in followup["messages"]]
        self.assertNotIn("turn-01", contents)
        self.assertIn("turn-16", contents)

    def test_btw_command_answers_a_detached_side_question(self):
        # /btw asks the model one side question without touching the
        # running conversation: the answer prints under a [btw] marker,
        # the side request carries only the system nudge and the
        # question, and the follow-up turn sees neither of them.
        result, endpoint = self.run_agent(
            [text_response("side-answer"), text_response("done")],
            "/btw what about the weather\n\nfollowup\n\n/exit\n\n",
        )
        self.assertIn("[btw] side-answer", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)
        side = endpoint.requests[0]
        self.assertEqual(len(side["messages"]), 2)
        self.assertEqual(side["messages"][0]["role"], "system")
        self.assertIn(
            "no conversation history is attached", side["messages"][0]["content"]
        )
        self.assertEqual(side["messages"][1]["role"], "user")
        self.assertEqual(side["messages"][1]["content"], "what about the weather")
        followup = endpoint.requests[1]
        self.assertEqual(side["model"], followup["model"])
        contents = [message.get("content") or "" for message in followup["messages"]]
        self.assertEqual(contents[-1], "followup")
        joined = "\n".join(contents)
        self.assertNotIn("what about the weather", joined)
        self.assertNotIn("side-answer", joined)

    def test_btw_without_a_question_prints_the_usage_hint(self):
        # Bare /btw never reaches the endpoint.
        result, endpoint = self.run_agent(
            [text_response("unused")],
            "/btw\n\n/exit\n\n",
        )
        self.assertIn(
            "usage: /btw <question> asks the model one side question", result.stdout
        )
        self.assertEqual(endpoint.requests, [])

    def test_btw_request_failure_reports_an_error_and_keeps_the_prompt(self):
        # The endpoint records the side request before its empty response
        # queue drops the connection, so the retries run out with the
        # body still inspectable and the failure line on screen.
        result, endpoint = self.run_agent(
            [],
            "/btw unreachable\n\n/exit\n\n",
            timeout=30,
        )
        self.assertIn("error: the side question request failed", result.stdout)
        self.assertGreaterEqual(len(endpoint.requests), 1)
        for request in endpoint.requests:
            self.assertEqual(len(request["messages"]), 2)
            self.assertEqual(request["messages"][1]["content"], "unreachable")
            self.assertIn(
                "no conversation history is attached", request["messages"][0]["content"]
            )

    def test_btw_flag_asks_one_side_question(self):
        # --btw spends the whole run on the side question before any
        # prompt: one info line naming the mode, one request carrying
        # only the question, and the answer printed with the [btw]
        # prefix.
        result, endpoint = self.run_agent(
            [text_response("forty-two")],
            "",
            flags=("--btw", "the answer to life?"),
        )
        self.assertIn("side question; Model:", result.stdout)
        self.assertIn("[btw] asking the model a side question...", result.stdout)
        self.assertIn("[btw] forty-two", result.stdout)
        self.assertEqual(len(endpoint.requests), 1)
        request = endpoint.requests[0]
        self.assertEqual(len(request["messages"]), 2)
        self.assertIn("side question", request["messages"][0]["content"])
        self.assertIn(
            "no conversation history is attached", request["messages"][0]["content"]
        )
        self.assertEqual(request["messages"][1]["content"], "the answer to life?")

    def test_btw_flag_requires_a_question(self):
        # Both a trailing bare --btw and an empty question value are
        # usage errors; whitespace-only is left to the handler's trim.
        for argv in (["--btw"], ["--btw", ""]):
            process = subprocess.run(
                [EXECUTABLE, *argv],
                input="",
                text=True,
                capture_output=True,
                timeout=5,
                env={"AI_API_URL": "http://127.0.0.1:1/v1", "PATH": os.environ["PATH"]},
            )
            self.assertEqual(process.returncode, 2)
            self.assertIn("error: --btw requires a non-empty question", process.stderr)

    def test_btw_flag_refuses_to_combine_with_other_modes(self):
        # The btw request carries only the question, so --btw rejects
        # the one-shot prompt, session selection, attachments, and the
        # TUI, the way -e keeps its own run single-purpose.
        for argv in (
            ["--btw", "why", "-e", "diagnose"],
            ["--btw", "why", "-S", "tag"],
            ["--btw", "why", "--continue"],
            # --resume gets a file so its own requires-a-file parse
            # check does not fire before the combination exclusion.
            ["--btw", "why", "--resume", "some-session.json"],
            ["--btw", "why", "-f", "/dev/null"],
            ["--btw", "why", "--ui"],
        ):
            process = subprocess.run(
                [EXECUTABLE, *argv],
                input="",
                text=True,
                capture_output=True,
                timeout=5,
                env={"AI_API_URL": "http://127.0.0.1:1/v1", "PATH": os.environ["PATH"]},
            )
            self.assertEqual(process.returncode, 2)
            self.assertIn("error: --btw cannot be combined with", process.stderr)

    def test_btw_flag_whitespace_question_prints_the_usage_hint(self):
        # Whitespace-only is not a CLI parse error: the handler trims
        # it and reports the /btw usage hint, so the flag matches the
        # command's semantics instead of second-guessing them.
        process = subprocess.run(
            [EXECUTABLE, "--btw", "   "],
            input="",
            text=True,
            capture_output=True,
            timeout=5,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "PATH": os.environ["PATH"],
                "HOME": self.scratch_home(),
            },
        )
        self.assertEqual(process.returncode, 1)
        self.assertIn(
            "usage: /btw <question> asks the model one side question",
            process.stdout,
        )

    def test_compact_command_folds_older_half(self):
        result, endpoint = self.run_agent(
            [
                text_response("answer-01"),
                text_response("answer-02"),
                text_response("folded: goal and decisions"),
                text_response("answer-03"),
            ],
            "turn-01\n\nturn-02\n\n/compact\n\nturn-03\n\n/exit\n\n",
            timeout=30,
        )
        self.assertIn("[context] Compacted 2 message(s)", result.stdout)
        summarize = self.summarize_request(endpoint)
        self.assertIsNotNone(summarize)
        self.assertIn("Existing summary:\n(none)", summarize["messages"][1]["content"])
        followup = endpoint.requests[-1]
        pinned = self.pinned_summary(followup)
        self.assertIsNotNone(pinned)
        self.assertIn("folded: goal and decisions", pinned["content"])
        contents = [m.get("content") or "" for m in followup["messages"]]
        self.assertNotIn("turn-01", contents)
        self.assertIn("turn-02", contents)
        self.assertIn(", compacted ×1", result.stdout)

    def test_compact_command_with_little_conversation_refuses(self):
        result, endpoint = self.run_agent(
            [text_response("answer-01")],
            "turn-01\n\n/compact\n\n/exit\n\n",
        )
        self.assertIn("[context] Too little conversation to compact safely yet.", result.stdout)
        self.assertNotIn("[context] Compacted", result.stdout)
        self.assertEqual(len(endpoint.requests), 1)

    def test_thinking_effort_is_sent_when_configured(self):
        result, endpoint = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            extra_env={"AI_THINKING": "low"},
        )
        self.assertIn("thinking: low", result.stdout)
        self.assertEqual(endpoint.requests[0]["reasoning_effort"], "low")

    def test_thinking_effort_is_absent_by_default(self):
        result, endpoint = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
        )
        self.assertIn("thinking: auto", result.stdout)
        self.assertNotIn("reasoning_effort", endpoint.requests[0])

    def test_invalid_thinking_effort_is_rejected(self):
        process = subprocess.run(
            [EXECUTABLE],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "AI_THINKING": "medium",
            },
            timeout=5,
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("AI_THINKING is invalid", process.stdout + process.stderr)

    def test_think_flag_supplies_effort(self):
        process, endpoint = self.run_agent_raw(
            [text_response("done")],
            ["--think", "high"],
            input=b"diagnose\n\n/exit\n\n",
        )
        self.assertIn(b"thinking: high", process.stdout)
        self.assertEqual(endpoint.requests[0]["reasoning_effort"], "high")

    def test_think_flag_wins_over_environment(self):
        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        process = subprocess.run(
            [EXECUTABLE, "--think", "high"],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "AI_THINKING": "low",
                "PATH": os.environ["PATH"],
            },
            timeout=10,
            check=True,
        )
        self.assertIn("thinking: high", process.stdout)
        self.assertEqual(endpoint.requests[0]["reasoning_effort"], "high")

    def test_think_flag_rejects_invalid_values(self):
        invalid = (
            ["--think", "medium", "-e", "x"],
            ["--think", "none", "-e", "x"],
            ["--think", "sideways", "-e", "x"],
            ["--think", "", "-e", "x"],
            # A trailing --think has no value to read at all.
            ["-e", "x", "--think"],
        )
        for args in invalid:
            with self.subTest(args=args):
                process = subprocess.run(
                    [EXECUTABLE, *args],
                    input="",
                    text=True,
                    capture_output=True,
                    env={"PATH": os.environ["PATH"]},
                    timeout=5,
                )
                self.assertEqual(process.returncode, 2)

    def test_thinking_effort_environment_is_case_insensitive(self):
        result, endpoint = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            extra_env={"AI_THINKING": "HIGH"},
        )
        self.assertIn("thinking: high", result.stdout)
        self.assertEqual(endpoint.requests[0]["reasoning_effort"], "high")

    def test_invalid_wrapup_rounds_is_rejected(self):
        process = subprocess.run(
            [EXECUTABLE],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "AI_WRAPUP_ROUNDS": "-2",
            },
            timeout=5,
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("AI_WRAPUP_ROUNDS is invalid", process.stdout + process.stderr)

    # Every response keeps the round loop alive, so the ladder runs to
    # its marks: with budget 4 and wrapup 2 the grace clamps to one
    # request — the toolless final reply, whose pin demands the answer
    # in text.
    def test_wrapup_grace_covers_the_budget_tail(self):
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(4)]
            + [text_response("done")],
            "diagnose\n\n/exit\n\n",
            tool_rounds="4",
            extra_env={"AI_WRAPUP_ROUNDS": "2"},
        )
        self.assertIn("[wrap-up grace entered: 1 request left]", result.stdout)
        self.assertIn("done", result.stdout)
        self.assertEqual(len(endpoint.requests), 5)
        # Every request up to the grace keeps the full tools array: the
        # ladder steers by notice, never by refusing a call, and only
        # the grace's final request drops the tools so the reply must be
        # text.
        for request in endpoint.requests[:4]:
            self.assertIn("tools", request)
        self.assertNotIn("tools", endpoint.requests[4])
        # The countdown pin rides as the newest user message of the
        # grace's final request, behind the pinned read ledger block.
        messages = endpoint.requests[4]["messages"]
        self.assertEqual(messages[-1]["role"], "user")
        self.assertIn("carries no tools", messages[-1]["content"])
        self.assertIn("final answer", messages[-1]["content"])
        # The turn answered in text, so no hard stop fired.
        self.assertNotIn("Stopped after", result.stdout)
        # A budget of 4 skips the advisory nudges entirely.
        self.assertNotIn("auto-steer", result.stdout)
        for request in endpoint.requests[:3]:
            for message in request["messages"]:
                self.assertNotIn("SYSTEM NOTICE", message.get("content") or "")

    def test_stall_ladder_nudges_all_three_tiers(self):
        # Budget 12 puts the advisory marks at rounds 1, 3, and 4
        # (an eighth, a quarter, three eighths): each nudge fires once,
        # rides exactly one request as a pinned block, and nothing
        # further fires between the final warning and the budget — the
        # turn here ends in text well before it. The run stays under
        # the message-window fold threshold, so every recorded request
        # is a conversation round.
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(4)]
            + [text_response("done")],
            "diagnose\n\n/exit\n\n",
            tool_rounds="12",
        )
        self.assertIn("[auto-steer: gentle nudge sent after 1 rounds]", result.stdout)
        self.assertIn("[auto-steer: firm nudge sent after 3 rounds]", result.stdout)
        self.assertIn("[auto-steer: final zero-edit warning sent after 4 rounds]", result.stdout)
        self.assertEqual(result.stdout.count("[auto-steer"), 3)
        self.assertNotIn("[wrap-up", result.stdout)
        self.assertNotIn("refused", result.stdout)
        self.assertIn("done", result.stdout)
        self.assertEqual(len(endpoint.requests), 5)
        # The nudge set at round k rides request k+1 as the newest
        # user-role message: gentle on 2, firm on 4, final blame on 5.
        # Every request keeps the full tools array — the ladder is
        # advisory, the turn ends in text only because the model gives
        # its answer.
        users = [m for m in endpoint.requests[1]["messages"] if m["role"] == "user"]
        self.assertIn("1 tool rounds used with no edits yet", users[-1]["content"])
        self.assertIn("answer directly if the request is read-only", users[-1]["content"])
        users = [m for m in endpoint.requests[3]["messages"] if m["role"] == "user"]
        self.assertIn("3 tool rounds used with no edits yet", users[-1]["content"])
        self.assertIn("stop redundant searches", users[-1]["content"])
        users = [m for m in endpoint.requests[4]["messages"] if m["role"] == "user"]
        self.assertIn("4 tool rounds elapsed with zero edits landed", users[-1]["content"])
        self.assertIn("check in with the user on how to proceed", users[-1]["content"])
        for request in endpoint.requests:
            self.assertIn("tools", request)
        self.assertEqual(result.stdout.count("[AI lists dir]"), 4)
        # The working indicator shows the notice count (n3 once the
        # final warning fired) and the zero-patch stall while it
        # happens; no wrapup pair exists before the budget.
        self.assertIn("round 5/12 n3, patch 0", result.stdout)
        self.assertNotIn("wrapup", result.stdout)
        # The request before the first nudge carries no notice.
        for message in endpoint.requests[0]["messages"]:
            self.assertNotIn("SYSTEM NOTICE", message.get("content") or "")
        # No nudge rides a request other than 2, 4, and 5.
        for index in (0, 2):
            for message in endpoint.requests[index]["messages"]:
                self.assertNotIn("SYSTEM NOTICE", message.get("content") or "")

    def test_wrapup_grace_runs_every_tool_until_the_final_request(self):
        # The grace is a runway, not a gate: with the turn's edits
        # already landed it still runs its full length, every request
        # except the last keeps the tools, and a mutating call inside
        # the grace executes and lands its change all the same. Budget 8
        # with a 2-request grace: the run stays under the
        # message-window fold threshold, so every recorded request is a
        # conversation round.
        workspace = self.make_workspace({"app.txt": "old\n"})
        first_patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "old\n"
            "=======\n"
            "new\n"
            ">>>>>>> REPLACE\n"
        )
        second_patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "new\n"
            "=======\n"
            "newer\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("search_replace", {"patch": first_patch})]
            + [named_tool_response("list_dir", {"path": "."}) for _ in range(7)]
            + [named_tool_response("search_replace", {"patch": second_patch})]
            + [text_response("done")],
            "diagnose\n\n/exit\n\n",
            tool_rounds="8",
            extra_env={"AI_WRAPUP_ROUNDS": "2"},
            workspace=workspace,
            full_access=True,
        )
        self.assertIn("[wrap-up grace entered: 2 requests left]", result.stdout)
        self.assertNotIn("refused", result.stdout)
        self.assertIn("done", result.stdout)
        self.assertEqual(len(endpoint.requests), 10)
        # Every request up to the grace's final keeps the tools array,
        # including the grace's first; only the last is toolless.
        for request in endpoint.requests[:9]:
            self.assertIn("tools", request)
        self.assertNotIn("tools", endpoint.requests[9])
        # The countdown pin rides the grace requests: request 9 counts
        # one more ahead, request 10 names the forced final reply.
        users = [m for m in endpoint.requests[8]["messages"] if m["role"] == "user"]
        self.assertIn("tool round budget is spent", users[-1]["content"])
        self.assertIn("1 more request before the hard stop", users[-1]["content"])
        users = [m for m in endpoint.requests[9]["messages"] if m["role"] == "user"]
        self.assertIn("carries no tools", users[-1]["content"])
        # The listings answered throughout, and the second patch — a
        # mutating call inside the grace — landed its change.
        self.assertIn("[AI lists dir]", result.stdout)
        self.assertEqual(result.stdout.count("[patch applied: 1 hunk"), 2)
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "newer\n")
        # The indicator names the grace in flight (round pair extended
        # to budget plus grace, wrapup pair counting the grace, and the
        # single notice — the entry) while it runs.
        self.assertIn("round 9/10, wrapup 1/2 n1, patch 1", result.stdout)
        # The turn answered in text on the final request, so no hard
        # stop fired.
        self.assertNotIn("Stopped after", result.stdout)

    def test_landed_patches_skip_the_stall_ladder(self):
        # A run that lands its edit early hears no advisory nudge for
        # the whole budget: the ladder exists for the zero-edit drift,
        # not for real work. The turn still runs to the budget, where a
        # one-request grace bounds it. The long conversation crosses the
        # fold threshold after the turn, so the summarize side request
        # is canned — it costs no scripted response.
        workspace = self.make_workspace({"app.txt": "old\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "old\n"
            "=======\n"
            "new\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("search_replace", {"patch": patch})]
            + [named_tool_response("list_dir", {"path": "."}) for _ in range(9)]
            + [text_response("done")],
            "diagnose\n\n/exit\n\n",
            tool_rounds="10",
            extra_env={"AI_WRAPUP_ROUNDS": "1"},
            workspace=workspace,
            full_access=True,
            summarize_response=text_response("folded summary"),
        )
        self.assertNotIn("auto-steer", result.stdout)
        self.assertIn("[wrap-up grace entered: 1 request left]", result.stdout)
        self.assertIn("done", result.stdout)
        # The working indicators count the landed edit from the round
        # after it applied; before the budget there is no wrapup pair.
        self.assertIn("[AI request active, round 2/10, patch 1]", result.stdout)
        # Conversation requests 1-10 keep the tools; request 11 is the
        # grace's toolless final; the post-turn fold trails it.
        self.assertEqual(len(endpoint.requests), 12)
        for request in endpoint.requests[:10]:
            self.assertIn("tools", request)
        self.assertNotIn("tools", endpoint.requests[10])
        messages = endpoint.requests[10]["messages"]
        self.assertEqual(messages[-1]["role"], "user")
        self.assertIn("carries no tools", messages[-1]["content"])
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "new\n")

    def test_patch_count_persists_across_turns(self):
        # The patch segment is conversation-scoped: an edit landed in an
        # earlier turn keeps counting, so the follow-up turn's first
        # request already reads patch 1 — a landed file is never called
        # zero — and the zero-edit ladder stays silent there instead of
        # re-arming against a model that just landed its work.
        workspace = self.make_workspace({})
        result, endpoint = self.run_agent(
            [
                named_tool_response("write_file", {"path": "new.txt", "content": "fresh\n"}),
                text_response("file created"),
                named_tool_response("list_dir", {"path": "."}),
                named_tool_response("list_dir", {"path": "."}),
                text_response("checked"),
            ],
            "create a file\n\n\nverify it\n\n\n/exit\n\n",
            tool_rounds="12",
            workspace=workspace,
            full_access=True,
        )
        self.assertNotIn("auto-steer", result.stdout)
        # Turn 2's first request is the round-1 line that counts the
        # turn-1 edit; turn 1's own round 1 predates the write and
        # reads patch 0.
        self.assertEqual(result.stdout.count("[AI request active, round 1/12, patch 1]"), 1)
        self.assertEqual(result.stdout.count("[AI request active, round 1/12, patch 0]"), 1)
        self.assertIn("[AI request active, round 2/12, patch 1]", result.stdout)
        with open(os.path.join(workspace, "new.txt")) as handle:
            self.assertEqual(handle.read(), "fresh\n")

    def test_subagent_landed_edits_join_the_patch_count(self):
        # A delegation's edits count through the child's parting
        # report: the task drain reads the child's final
        # "[subagent] landed N edit(s)" line out of the bounded output
        # tail and adds it to the conversation's counter, so the
        # banner's patch segment reads the delegation's work from the
        # next round on, and the zero-edit ladder stays silent for a
        # turn whose only landed edit lives in the child. Budget 12
        # puts the advisory marks at rounds 1, 3, and 4: the read-only
        # round 1 fires the gentle nudge before the delegation runs,
        # and the child's landed edit silences the firm and final
        # checkpoints the later rounds reach.
        workspace = self.make_workspace({})
        result, endpoint = self.run_agent(
            [
                named_tool_response("list_dir", {"path": "."}),
                named_tool_response("task", {"prompt": "create made.txt"}),
                named_tool_response("write_file", {"path": "made.txt", "content": "fresh\n"}),
                text_response("subagent done"),
                named_tool_response("list_dir", {"path": "."}),
                named_tool_response("list_dir", {"path": "."}),
                text_response("all done"),
            ],
            "delegate\n\n/exit\n\n",
            tool_rounds="12",
            workspace=workspace,
            full_access=True,
            timeout=30,
        )
        # The child's parting report streams live to the terminal...
        self.assertIn("subagent done", result.stdout)
        self.assertIn("[subagent] landed 1 edit(s)", result.stdout)
        # ...and rides the tool result the model reads.
        tool_reply = self.tool_replies(endpoint, 4)[-1]
        self.assertIn("exit status 0", tool_reply["content"])
        self.assertIn("[subagent] landed 1 edit(s)", tool_reply["content"])
        # Only the pre-delegation gentle nudge fires; the firm and
        # final checkpoints at rounds 3 and 4 pass with edits counted.
        self.assertEqual(result.stdout.count("[auto-steer"), 1)
        self.assertIn("[auto-steer: gentle nudge sent after 1 rounds]", result.stdout)
        # The banner counts the delegation's edit from round 3 on,
        # keeping the gentle nudge's notice count.
        self.assertIn("[AI request active, round 3/12 n1, patch 1]", result.stdout)
        self.assertIn("[AI request active, round 4/12 n1, patch 1]", result.stdout)
        # Parent rounds 1-5 plus the child's two requests.
        self.assertEqual(len(endpoint.requests), 7)
        with open(os.path.join(workspace, "made.txt")) as handle:
            self.assertEqual(handle.read(), "fresh\n")
        self.assertIn("all done", result.stdout)

    def test_stall_ladder_scales_with_the_budget(self):
        # Budget 18 moves the marks with it — gentle at 2, firm at 4,
        # final blame at 6 — one step up from the budget-12 marks of
        # 1, 3, and 4, and still clear of the message-window fold
        # threshold.
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(6)]
            + [text_response("done")],
            "diagnose\n\n/exit\n\n",
            tool_rounds="18",
        )
        self.assertIn("[auto-steer: gentle nudge sent after 2 rounds]", result.stdout)
        self.assertIn("[auto-steer: firm nudge sent after 4 rounds]", result.stdout)
        self.assertIn("[auto-steer: final zero-edit warning sent after 6 rounds]", result.stdout)
        self.assertEqual(result.stdout.count("[auto-steer"), 3)
        self.assertEqual(len(endpoint.requests), 7)
        users = [m for m in endpoint.requests[2]["messages"] if m["role"] == "user"]
        self.assertIn("2 tool rounds used with no edits yet", users[-1]["content"])
        for request in endpoint.requests:
            self.assertIn("tools", request)

    def test_small_budgets_skip_the_stall_nudges(self):
        # A budget of 8 or fewer never nudges: the wrap-up grace past
        # the budget (2 requests here) is all the steering it gets.
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(9)]
            + [text_response("done")],
            "diagnose\n\n/exit\n\n",
            tool_rounds="8",
        )
        self.assertNotIn("auto-steer", result.stdout)
        self.assertIn("[wrap-up grace entered: 2 requests left]", result.stdout)
        self.assertEqual(len(endpoint.requests), 10)
        for request in endpoint.requests[:9]:
            self.assertIn("tools", request)
        self.assertNotIn("tools", endpoint.requests[9])

    def test_stall_ladder_escalates_four_rounds_after_a_nudge(self):
        # The fixed marks are ceilings, not appointments: budget 40
        # schedules gentle 5, firm 10, and final 15, but a nudge that
        # changes nothing pulls the next tier four rounds closer, so
        # the firm blame lands at 9 and the final warning at 13 — the
        # ladder tightens to match the stall it is watching.
        # The script runs several replies past the final tier's
        # round: the context folds re-issue their rounds, and every
        # re-issue spends a scripted response, so a shorter script
        # hands the "done" text to a request whose reply must keep
        # the turn alive through the checkpoint that fires the final
        # warning. Each fold's summarize side-request gets its own
        # scripted reply, so it cannot eat the tool responses the
        # scenario depends on — sixteen round requests plus two fold
        # side-requests, the turn ending on the done text at round
        # 16, three rounds past the final warning. The fold round
        # trips get subprocess headroom beyond the ten-second
        # default, matching the other fold scenarios.
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(15)]
            + [text_response("done")],
            "diagnose\n\n/exit\n\n",
            tool_rounds="40",
            summarize_response=text_response("folded summary"),
            timeout=90,
        )
        self.assertIn("[auto-steer: gentle nudge sent after 5 rounds]", result.stdout)
        self.assertIn("[auto-steer: firm nudge sent after 9 rounds]", result.stdout)
        self.assertIn("[auto-steer: final zero-edit warning sent after 13 rounds]", result.stdout)
        self.assertEqual(result.stdout.count("[auto-steer"), 3)
        self.assertEqual(len(endpoint.requests), 18)
        # The round requests all carry the tools array; the folds'
        # summarize side-requests — detected the way the harness's
        # own endpoint detects them — are the two exceptions.
        for request in endpoint.requests:
            if "running summary" in request["messages"][0]["content"]:
                continue
            self.assertIn("tools", request)

    def test_stall_ladder_stays_silent_once_an_edit_lands(self):
        # The escalation only watches zero-edit drift: a write that
        # answers the gentle nudge closes the gate, and neither the
        # scheduled nor the accelerated firm tier fires at round 9,
        # where an ignored nudge would have pulled the tier early.
        workspace = self.make_workspace({})
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(5)]
            + [named_tool_response("write_file", {"path": "mid.txt", "content": "fresh\n"})]
            + [named_tool_response("list_dir", {"path": "."}) for _ in range(3)]
            + [text_response("done")],
            "build\n\n/exit\n\n",
            tool_rounds="40",
            workspace=workspace,
            full_access=True,
        )
        self.assertIn("[auto-steer: gentle nudge sent after 5 rounds]", result.stdout)
        self.assertNotIn("firm nudge", result.stdout)
        self.assertNotIn("final zero-edit warning", result.stdout)
        self.assertEqual(result.stdout.count("[auto-steer"), 1)
        self.assertIn("[AI request active, round 6/40 n1, patch 0]", result.stdout)
        self.assertIn("[AI request active, round 7/40 n1, patch 1]", result.stdout)
        self.assertEqual(len(endpoint.requests), 10)
        with open(os.path.join(workspace, "mid.txt")) as handle:
            self.assertEqual(handle.read(), "fresh\n")

    def test_gentle_nudge_cites_the_task_state_plan(self):
        # A live plan sharpens the advice: the gentle tier still fires
        # at round 1, but its message points at the open step by name
        # instead of relying on the static zero-edit wording alone.
        result, endpoint = self.run_agent(
            [
                task_state_response(
                    {"replace": [{"id": 1, "title": "write the config file"}]}
                ),
                named_tool_response("list_dir", {"path": "."}),
                text_response("done"),
            ],
            "follow the plan\n\n/exit\n\n",
            tool_rounds="12",
        )
        self.assertIn("[auto-steer: gentle nudge sent after 1 rounds]", result.stdout)
        self.assertEqual(result.stdout.count("[auto-steer"), 1)
        users = [m for m in endpoint.requests[1]["messages"] if m["role"] == "user"]
        self.assertIn("write the config file", users[-1]["content"])
        self.assertEqual(len(endpoint.requests), 3)

    def test_zero_grace_keeps_the_toolless_final_request(self):
        # AI_WRAPUP_ROUNDS = 0 collapses the grace to the single
        # toolless final request: the budget is followed by exactly one
        # request, then the hard stop when its response still wants
        # tools.
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(5)],
            "diagnose\n\n/exit\n\n",
            tool_rounds="4",
            extra_env={"AI_WRAPUP_ROUNDS": "0"},
        )
        self.assertIn("[wrap-up grace entered: 1 request left]", result.stdout)
        self.assertIn("Stopped after 5 tool rounds (round budget 4, wrap-up 1)", result.stdout)
        self.assertEqual(len(endpoint.requests), 5)
        # Every request of the budget keeps its tools; only the final
        # request — the grace's one — drops them.
        for request in endpoint.requests[:4]:
            self.assertIn("tools", request)
        self.assertNotIn("tools", endpoint.requests[4])
        messages = endpoint.requests[4]["messages"]
        self.assertEqual(messages[-1]["role"], "user")
        self.assertIn("carries no tools", messages[-1]["content"])
        # No advisory nudges at a budget of 4.
        self.assertNotIn("auto-steer", result.stdout)

    # The ladder follows the budget, not a fixed round: any turn that
    # finishes far below the marks hears nothing at all.
    def test_wrapup_notices_stay_silent_below_threshold(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("list_dir", {"path": "."}),
                named_tool_response("list_dir", {"path": "."}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
        )
        self.assertNotIn("auto-steer", result.stdout)
        self.assertNotIn("[wrap-up", result.stdout)
        self.assertIn("done", result.stdout)
        self.assertEqual(len(endpoint.requests), 3)
        for request in endpoint.requests:
            for message in request["messages"]:
                self.assertNotIn("SYSTEM NOTICE", message.get("content") or "")

    def run_config_agent(self, home, text="diagnose\n\n/exit\n\n"):
        return self.run_agent(
            [text_response("done")],
            text,
            extra_env={"HOME": home},
        )

    # -- ~/.ai/settings.json ----------------------------------------------

    def test_settings_file_supplies_thinking_effort(self):
        home = self.make_settings_home('{\n  "env": {\n    "AI_THINKING": "high"\n  }\n}\n')
        result, endpoint = self.run_config_agent(home)
        self.assertIn("thinking: high", result.stdout)
        self.assertEqual(endpoint.requests[0]["reasoning_effort"], "high")

    def test_think_flag_wins_over_settings_file(self):
        home = self.make_settings_home('{\n  "env": {\n    "AI_THINKING": "low"\n  }\n}\n')
        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        process = subprocess.run(
            [EXECUTABLE, "--think", "high"],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "HOME": home,
                "PATH": os.environ["PATH"],
            },
            timeout=10,
            check=True,
        )
        self.assertIn("thinking: high", process.stdout)
        self.assertEqual(endpoint.requests[0]["reasoning_effort"], "high")

    def test_think_flag_off_maps_to_none(self):
        # off is the one value that changes on the wire: the endpoint
        # expects reasoning_effort "none", whatever case the user typed.
        for level in ("off", "OFF", "Off"):
            with self.subTest(level=level):
                process, endpoint = self.run_agent_raw(
                    [text_response("done")],
                    ["--think", level],
                    input=b"diagnose\n\n/exit\n\n",
                )
                self.assertEqual(process.returncode, 0)
                self.assertIn(b"thinking: none", process.stdout)
                self.assertEqual(endpoint.requests[0]["reasoning_effort"], "none")

    def test_settings_file_duplicate_key_last_wins(self):
        home = self.make_settings_home(
            '{\n  "env": {\n    "AI_MODEL": "first",\n    "AI_MODEL": "second"\n  }\n}\n'
        )
        result, _ = self.run_config_agent(home)
        self.assertIn("Model: second", result.stdout)

    def test_settings_file_environment_wins(self):
        home = self.make_settings_home('{\n  "env": {\n    "AI_MODEL": "file-model"\n  }\n}\n')
        result, _ = self.run_config_agent(home)
        self.assertIn("Model: file-model", result.stdout)
        result, _ = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            extra_env={"HOME": home, "AI_MODEL": "env-model"},
        )
        self.assertIn("Model: env-model", result.stdout)
        self.assertNotIn("file-model", result.stdout)

    def test_settings_file_flag_wins_over_file_and_environment(self):
        home = self.make_settings_home('{\n  "env": {\n    "AI_MODEL": "file-model"\n  }\n}\n')
        result, _ = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            model="flag-model",
            extra_env={"HOME": home, "AI_MODEL": "env-model"},
        )
        self.assertIn("Model: flag-model", result.stdout)

    def test_settings_file_missing_is_silent(self):
        home = self.make_settings_home()
        result, _ = self.run_config_agent(home)
        self.assertIn("tool rounds: 128", result.stdout)
        self.assertNotIn("settings.json", result.stdout + result.stderr)

    def test_banner_marks_the_external_search_engine(self):
        # The knob line stays untouched; the switch gets its own row
        # only when it moved the searches off the built-in tools, so
        # the default banner keeps its height and the row cannot lie.
        result, _ = self.run_agent([text_response("done")], "diagnose\n\n/exit\n\n")
        self.assertIn("tool rounds: 128", result.stdout)
        self.assertNotIn("Search:", result.stdout)
        result, _ = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            extra_env={"AI_SEARCH_ENGINE": "external"},
        )
        self.assertIn("Search: host rg and fd (external)\n", result.stdout)
        home = self.make_settings_home('{\n  "env": {\n    "AI_SEARCH_ENGINE": "external"\n  }\n}\n')
        result, _ = self.run_config_agent(home)
        self.assertIn("Search: host rg and fd (external)\n", result.stdout)

    def test_settings_file_values_pass_through_validation(self):
        home = self.make_settings_home('{\n  "env": {\n    "AI_TOOL_ROUNDS": "1025"\n  }\n}\n')
        process = subprocess.run(
            [EXECUTABLE],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "PATH": os.environ["PATH"],
                "HOME": home,
            },
            timeout=5,
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("AI_TOOL_ROUNDS is invalid", process.stdout + process.stderr)

    def test_settings_file_api_key_permission_warning(self):
        home = self.make_settings_home(
            '{\n  "env": {\n    "AI_API_KEY": "secret"\n  }\n}\n', mode=0o644
        )
        result, _ = self.run_config_agent(home)
        self.assertIn("world-readable", result.stderr)
        os.chmod(os.path.join(home, ".ai", "settings.json"), 0o600)
        result, _ = self.run_config_agent(home)
        self.assertNotIn("world-readable", result.stderr)

    def test_settings_file_supplies_settings(self):
        home = self.make_settings_home(
            '{\n  "env": {\n    "AI_MODEL": "json model",\n    "AI_TOOL_ROUNDS": "9"\n  }\n}\n'
        )
        result, _ = self.run_config_agent(home)
        self.assertIn("Model: json model", result.stdout)
        self.assertIn("tool rounds: 9", result.stdout)

    def test_settings_file_tilde_directory_grant(self):
        # additionalDirectories expands ~ against $HOME at parse and
        # realpaths at startup, so the banner shows the expanded path
        # with its mode.
        home = self.make_settings_home(
            "{\n"
            '  "permissions": {\n'
            '    "additionalDirectories": ["~/shared"]\n'
            "  }\n"
            "}\n"
        )
        granted = os.path.join(home, "shared")
        os.mkdir(granted)
        workspace = self.make_workspace({})
        result, _ = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            workspace=workspace,
            extra_env={"HOME": home},
        )
        self.assertIn("Extra directories: /tmp (read-write)", result.stdout)
        self.assertIn(f"{granted} (read-write)", result.stdout)

    def test_settings_file_malformed_is_rejected(self):
        home = self.make_settings_home("{ not json\n")
        process = subprocess.run(
            [EXECUTABLE],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "PATH": os.environ["PATH"],
                "HOME": home,
            },
            timeout=5,
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("malformed JSON", process.stderr)

    def test_settings_file_unknown_key_is_rejected(self):
        home = self.make_settings_home('{\n  "AI_MODELL": "x"\n}\n')
        process = subprocess.run(
            [EXECUTABLE],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "PATH": os.environ["PATH"],
                "HOME": home,
            },
            timeout=5,
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("unknown key AI_MODELL", process.stderr)

    def test_settings_file_unknown_permissions_member_is_rejected(self):
        home = self.make_settings_home(
            '{\n  "permissions": {\n    "extraDirectories": []\n  }\n}\n'
        )
        process = subprocess.run(
            [EXECUTABLE],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "PATH": os.environ["PATH"],
                "HOME": home,
            },
            timeout=5,
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("unknown permissions member", process.stderr)

    def test_settings_file_non_string_value_is_rejected(self):
        home = self.make_settings_home('{\n  "env": {\n    "AI_MODEL": 5\n  }\n}\n')
        process = subprocess.run(
            [EXECUTABLE],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "PATH": os.environ["PATH"],
                "HOME": home,
            },
            timeout=5,
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("value for AI_MODEL", process.stderr)
        self.assertIn("must be a string", process.stderr)

    def test_settings_file_empty_env_keeps_defaults(self):
        # "env": {} is the neutral file: it parses cleanly and leaves
        # every setting to the environment and the built-in defaults.
        home = self.make_settings_home(
            '{\n  "env": {},\n  "permissions": {\n    "additionalDirectories": []\n  }\n}\n'
        )
        result, _ = self.run_config_agent(home)
        self.assertIn("Model: glm-5.3", result.stdout)
        self.assertIn("tool rounds: 128", result.stdout)

    def test_settings_file_top_level_env_key_names_the_move(self):
        # A known environment key at the top level is the flat layout an
        # older scaffold wrote; the error must say where it belongs
        # instead of calling a real key unknown.
        home = self.make_settings_home('{\n  "AI_MODEL": "flat"\n}\n')
        process = subprocess.run(
            [EXECUTABLE],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "PATH": os.environ["PATH"],
                "HOME": home,
            },
            timeout=5,
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn('AI_MODEL must move under "env"', process.stderr)

    def test_settings_file_unknown_env_key_is_rejected(self):
        home = self.make_settings_home('{\n  "env": {\n    "AI_MODELL": "x"\n  }\n}\n')
        process = subprocess.run(
            [EXECUTABLE],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "PATH": os.environ["PATH"],
                "HOME": home,
            },
            timeout=5,
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("unknown key AI_MODELL in env", process.stderr)

    def test_settings_file_env_must_be_an_object(self):
        home = self.make_settings_home('{\n  "env": "glm-5.3"\n}\n')
        process = subprocess.run(
            [EXECUTABLE],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "PATH": os.environ["PATH"],
                "HOME": home,
            },
            timeout=5,
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("env in", process.stderr)
        self.assertIn("must be an object", process.stderr)

    def test_add_dir_appends_to_the_settings_grants(self):
        # Both grant sources ride one run: the settings list registers
        # first, then --add-dir, so the banner shows the pair.
        home = self.make_settings_home(
            "{\n"
            '  "permissions": {\n'
            '    "additionalDirectories": ["~/from-settings"]\n'
            "  }\n"
            "}\n"
        )
        from_settings = os.path.join(home, "from-settings")
        os.mkdir(from_settings)
        from_flag = os.path.join(home, "from-flag")
        os.mkdir(from_flag)
        workspace = self.make_workspace({})
        result, _ = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            workspace=workspace,
            extra_env={"HOME": home},
            flags=("--add-dir", from_flag),
        )
        self.assertIn(f"{from_settings} (read-write)", result.stdout)
        self.assertIn(f"{from_flag} (read-write)", result.stdout)
        self.assertLess(
            result.stdout.index(f"{from_settings} (read-write)"),
            result.stdout.index(f"{from_flag} (read-write)"),
        )

    def test_init_config_writes_private_template(self):
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        process = subprocess.run(
            [EXECUTABLE, "--init-config"],
            text=True,
            capture_output=True,
            env={"PATH": os.environ["PATH"], "HOME": home},
            timeout=5,
        )
        self.assertEqual(process.returncode, 0)
        self.assertIn("wrote", process.stdout)
        path = os.path.join(home, ".ai", "settings.json")
        with open(path, encoding="utf-8") as handle:
            content = handle.read()
        self.assertIn('"AI_MODEL": "glm-5.3"', content)
        self.assertTrue(content.startswith("{"))
        # The scaffold is real JSON, so it round-trips through a parser.
        settings = json.loads(content)
        self.assertEqual(settings["env"]["AI_MODEL"], "glm-5.3")
        # The search-engine scaffold is the neutral empty value: the
        # built-in walker, same as the key unset.
        self.assertEqual(settings["env"]["AI_SEARCH_ENGINE"], "")
        self.assertEqual(settings["permissions"]["additionalDirectories"], [])
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)
        self.assertEqual(os.stat(os.path.join(home, ".ai")).st_mode & 0o777, 0o700)
        # Every scaffold value is the built-in default, so running against
        # the fresh file leaves every default in place.
        result, _ = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            extra_env={"HOME": home},
        )
        self.assertIn("tool rounds: 128", result.stdout)

    def test_init_config_refuses_overwrite(self):
        home = self.make_settings_home('{\n  "env": {\n    "AI_MODEL": "keep"\n  }\n}\n')
        process = subprocess.run(
            [EXECUTABLE, "--init-config"],
            text=True,
            capture_output=True,
            env={"PATH": os.environ["PATH"], "HOME": home},
            timeout=5,
        )
        self.assertEqual(process.returncode, 1)
        self.assertIn("already exists", process.stderr)
        with open(os.path.join(home, ".ai", "settings.json"), encoding="utf-8") as handle:
            self.assertEqual(handle.read(), '{\n  "env": {\n    "AI_MODEL": "keep"\n  }\n}\n')

    def test_init_config_requires_home(self):
        process = subprocess.run(
            [EXECUTABLE, "--init-config"],
            text=True,
            capture_output=True,
            env={"PATH": os.environ["PATH"]},
            timeout=5,
        )
        self.assertEqual(process.returncode, 1)
        self.assertIn("HOME is not set", process.stderr)

    def test_default_run_is_ephemeral(self):
        with tempfile.TemporaryDirectory() as workspace:
            result, endpoint = self.run_agent(
                [text_response("ok")],
                "hello\n\n/exit\n\n",
                cwd=workspace,
            )
            self.assertFalse(os.path.exists(os.path.join(workspace, ".ai")))
        self.assertIn("Session: ephemeral", result.stdout)
        self.assertIn("(-S <name> saves it)", result.stdout)

    def test_streamed_text_prints_once_with_header(self):
        result, endpoint = self.run_agent(
            [sse_response(deltas=["Hello", " streamed", " world"])],
            "go\n\n/exit\n\n",
        )
        self.assertEqual(result.stdout.count("[AI Response]:"), 1)
        self.assertIn("Hello streamed world", result.stdout)
        self.assertIs(endpoint.requests[0].get("stream"), True)

    def test_streamed_control_bytes_print_visible_not_raw(self):
        # A "ESC ( 0" in streamed text used to leave the terminal in the
        # DEC graphics charset, garbling every later line. The screen copy
        # must show the bytes escaped; the model keeps the raw text.
        result, endpoint = self.run_agent(
            [sse_response(deltas=["before\u001b(0after", "\u000e tail"])],
            "go\n\n/exit\n\n",
        )
        self.assertIn("before\\x1b(0after\\x0e tail", result.stdout)
        self.assertNotIn("\u001b", result.stdout)
        self.assertNotIn("\u000e", result.stdout)

    def test_command_output_control_bytes_print_visible(self):
        arguments = json.dumps({"command": "printf 'x\\033(0y\\n'"})
        result, endpoint = self.run_agent(
            [
                sse_response(
                    tool_call_deltas=[
                        {
                            "index": 0,
                            "id": "call-1",
                            "type": "function",
                            "function": {
                                "name": "run_terminal_command",
                                "arguments": arguments,
                            },
                        }
                    ]
                ),
                text_response("done"),
            ],
            "diagnose\n\na\n\n\n/exit\n\n",
        )
        self.assertIn("x\\x1b(0y", result.stdout)
        self.assertNotIn("\x1b(", result.stdout)
        replies = self.tool_replies(endpoint)
        self.assertIn("\x1b(0y", replies[0]["content"])

    def test_endpoint_error_message_control_bytes_print_visible(self):
        body = json.dumps({"error": {"message": "boom\u001b(0now"}}).encode()
        response = (
            b"HTTP/1.1 400 Bad Request\r\n"
            b"Content-Type: application/json\r\n"
            b"Content-Length: "
            + str(len(body)).encode()
            + b"\r\n"
            b"Connection: close\r\n\r\n"
            + body
        )
        result, endpoint = self.run_agent([response], "go\n\n/exit\n\n")
        self.assertIn("boom\\x1b(0now", result.stdout)
        self.assertNotIn("\x1b(", result.stdout)

    def test_refresh_command_without_tty_reports_instead_of_writing_bytes(self):
        # /refresh re-applies the startup charset heal; with stdout piped
        # (as here, and under the TUI) it must say so instead of writing
        # the ESC ( B / SI control bytes into the pipe.
        result, endpoint = self.run_agent(
            [text_response("unused")],
            "/refresh\n\n/exit\n\n",
        )
        self.assertIn("[refresh] nothing to restore: stdout is not a terminal", result.stdout)
        self.assertNotIn("\x1b(", result.stdout)
        self.assertEqual(endpoint.requests, [])

    def test_streamed_tool_call_arguments_assemble_across_deltas(self):
        result, endpoint = self.run_agent(
            [
                sse_response(
                    tool_call_deltas=[
                        {
                            "index": 0,
                            "id": "call-1",
                            "type": "function",
                            "function": {
                                "name": "run_terminal_command",
                                "arguments": '{"comm',
                            },
                        },
                        {"index": 0, "function": {"arguments": 'and": "echo hi"}'}},
                    ]
                ),
                text_response("done"),
            ],
            "diagnose\n\na\n\n\n/exit\n\n",
        )
        self.assertIn("[AI requests command]: echo hi", result.stdout)
        self.assertIn("hi", result.stdout)
        replies = self.tool_replies(endpoint)
        self.assertIn("hi", replies[0]["content"])

    def test_streamed_tool_arguments_overflow_is_reported_per_call(self):
        # A patch whose streamed arguments outrun the delivery bound is one
        # broken call, not a broken stream: the sibling call in the same
        # round still runs, the oversize call answers with the tool, the
        # bound, and the recovery, and the model sees that error in the
        # next request so it can retry with smaller patches.
        oversized = json.dumps({"patch": "b" * 90000})
        result, endpoint = self.run_agent(
            [
                sse_response(
                    tool_call_deltas=[
                        {
                            "index": 0,
                            "id": "call-oversize",
                            "type": "function",
                            "function": {
                                "name": "search_replace",
                                "arguments": oversized[0:30000],
                            },
                        },
                        {"index": 0, "function": {"arguments": oversized[30000:60000]}},
                        {"index": 0, "function": {"arguments": oversized[60000:]}},
                        {
                            "index": 1,
                            "id": "call-healthy",
                            "type": "function",
                            "function": {
                                "name": "run_terminal_command",
                                "arguments": '{"command": "echo hi"}',
                            },
                        },
                    ]
                ),
                text_response("done"),
            ],
            "diagnose\n\na\n\n\n/exit\n\n",
        )
        self.assertIn("[AI requests command]: echo hi", result.stdout)
        self.assertIn("hi", result.stdout)
        self.assertIn(
            "Error: the search_replace call exceeded the 82944 byte "
            "streamed-argument limit and its arguments were discarded, "
            "so nothing ran. Land the change as smaller patches, one file "
            "per search_replace call, and read only the range you need.",
            result.stdout,
        )
        self.assertIn("done", result.stdout)
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "exceeded the 82944 byte streamed-argument limit", replies[0]["content"]
        )
        self.assertIn("hi", replies[1]["content"])

    def test_streamed_argument_bound_is_derived_from_the_patch_limit(self):
        # The delivery bound must stay derived arithmetic, not a magic
        # number that drifts from the tool layer: a full patch arrives
        # JSON-escaped, worst case roughly doubling it, so the stream limit
        # is 2 * MAX_PATCH plus the command buffer and headroom, and the
        # dispatcher reports that same number in its recovery message.
        with open(os.path.join(ROOT, "tool.h"), encoding="utf-8") as header:
            defines = header.read()
        self.assertIn("#define MAX_PATCH (36 * 1024)", defines)
        self.assertIn(
            "#define MAX_STREAM_ARGUMENTS (2 * MAX_PATCH + MAX_COMMAND + 1024)",
            defines,
        )
        self.assertNotIn("#define MAX_PATCH (64 * 1024)", defines)

    def test_stream_falls_back_to_buffered_json(self):
        result, endpoint = self.run_agent(
            [text_response("buffered")],
            "go\n\n/exit\n\n",
        )
        self.assertEqual(result.stdout.count("[AI Response]:"), 1)
        self.assertIn("buffered", result.stdout)
        self.assertIs(endpoint.requests[0].get("stream"), True)

    def test_stream_ignores_comments_and_metadata_fields(self):
        result, _ = self.run_agent(
            [
                sse_response(
                    deltas=["alpha", "beta"],
                    extra_lines=[": keep-alive", "event: delta", "id: 42", "retry: 100"],
                )
            ],
            "go\n\n/exit\n\n",
        )
        self.assertIn("alphabeta", result.stdout)
        self.assertNotIn("keep-alive", result.stdout)
        self.assertNotIn("retry", result.stdout)
        self.assertNotIn("event", result.stdout)

    def test_stream_reports_midstream_error(self):
        result, _ = self.run_agent(
            [
                sse_response(
                    deltas=["partial"],
                    extra_lines=[
                        "data: " + json.dumps({"error": {"message": "boom"}})
                    ],
                )
            ],
            "go\n\n/exit\n\n",
        )
        self.assertIn("error: AI endpoint: boom", result.stdout)
        # An explicit error event is definitive: no retry notice, no
        # generic protocol-error companion line.
        self.assertNotIn("retrying", result.stdout)
        self.assertNotIn("Protocol error", result.stdout)
        self.assertNotIn("Hello", result.stdout)

    def test_stream_completes_without_done_marker(self):
        result, _ = self.run_agent(
            [sse_response(deltas=["tail-less"], done=False)],
            "go\n\n/exit\n\n",
        )
        self.assertIn("tail-less", result.stdout)
        self.assertEqual(result.stdout.count("[AI Response]:"), 1)

    def test_streamed_usage_feeds_exit_summary(self):
        result, _ = self.run_agent(
            [
                sse_response(
                    deltas=["ok"],
                    usage={
                        "prompt_tokens": 12400,
                        "completion_tokens": 3100,
                        "total_tokens": 15500,
                    },
                )
            ],
            "go\n\n/exit\n\n",
        )
        self.assertIn(
            "[usage] tokens: 12.4k in / 3.1k out, 1 rounds, context 12.4k",
            result.stdout,
        )

    def test_stream_discards_reasoning_deltas_beyond_buffer(self):
        # The raw stream is scanned and discarded, never retained: a stream
        # larger than the response buffer (256 KiB) whose reasoning deltas
        # carry no answer must still deliver the answer, on the first
        # attempt, with no retry storm.
        response = sse_response(deltas=["answer"], extra_lines=reasoning_storm(2600))
        self.assertGreater(len(response), 262144)
        result, endpoint = self.run_agent([response], "go\n\n/exit\n\n")
        self.assertIn("answer", result.stdout)
        self.assertNotIn("retrying", result.stdout)
        self.assertNotIn("AI stream ended without content", result.stdout)
        self.assertEqual(len(endpoint.requests), 1)

    def test_stream_discards_reasoning_before_tool_call(self):
        # The tool-call round is the same story: reasoning first, then the
        # call, and the call must survive a reasoning storm that dwarfs the
        # response buffer.
        response = sse_response(
            tool_call_deltas=[
                {
                    "index": 0,
                    "id": "call-1",
                    "type": "function",
                    "function": {"name": "run_terminal_command", "arguments": '{"command": "echo hi"}'},
                }
            ],
            extra_lines=reasoning_storm(2600),
        )
        self.assertGreater(len(response), 262144)
        result, endpoint = self.run_agent(
            [response, text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
        )
        self.assertIn("[AI requests command]: echo hi", result.stdout)
        self.assertIn("hi", result.stdout)
        self.assertNotIn("retrying", result.stdout)
        self.assertNotIn("AI stream ended without content", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)

    def test_ai_stream_zero_sends_no_stream_flag(self):
        result, endpoint = self.run_agent(
            [text_response("plain")],
            "go\n\n/exit\n\n",
            extra_env={"AI_STREAM": "0"},
        )
        self.assertNotIn("stream", endpoint.requests[0])
        self.assertEqual(result.stdout.count("[AI Response]:"), 1)
        self.assertIn("plain", result.stdout)

    # -- The /undo command ------------------------------------------------

    def test_undo_round_trip_restores_the_file_and_tells_the_model(self):
        # The journal inverts its own record: the file is byte-identical
        # after /undo, the worklog pin stops claiming the edit, and the
        # next request carries a HUMAN UNDID user message so the model
        # re-reads the files instead of colliding with stale context.
        workspace = self.make_workspace({"app.txt": "alpha\nbeta\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "alpha\n"
            "=======\n"
            "ALPHA\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("search_replace", {"patch": patch}),
                text_response("answer-01"),
                text_response("answer-02"),
            ],
            "diagnose\n\n/undo\n\nnext question\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
            timeout=30,
        )
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "alpha\nbeta\n")
        self.assertIn("[undo] reverted 1 hunk in app.txt.", result.stdout)
        # The worklog pin claimed the edit on the tool-result round and is
        # gone from the round after the undo.
        self.assertIsNotNone(self.pinned_patches(endpoint.requests[1]))
        self.assertIsNone(self.pinned_patches(endpoint.requests[2]))
        undid = [
            message["content"]
            for message in endpoint.requests[2]["messages"]
            if message.get("role") == "user"
            and (message.get("content") or "").startswith("HUMAN UNDID")
        ]
        self.assertEqual(len(undid), 1)
        self.assertIn("reverted the last 1 patch (app.txt)", undid[0])

    def test_undo_count_pops_in_reverse_order(self):
        # /undo <n> walks the stack newest-first, so the second patch's
        # inverse runs before the first's and the report names them in
        # that order.
        workspace = self.make_workspace({"a.txt": "one\n", "b.txt": "two\n"})
        first_patch = (
            "a.txt\n"
            "<<<<<<< SEARCH\n"
            "one\n"
            "=======\n"
            "ONE\n"
            ">>>>>>> REPLACE\n"
        )
        second_patch = (
            "b.txt\n"
            "<<<<<<< SEARCH\n"
            "two\n"
            "=======\n"
            "TWO\n"
            ">>>>>>> REPLACE\n"
        )
        result, _ = self.run_agent(
            [
                named_tool_response("search_replace", {"patch": first_patch}),
                named_tool_response("search_replace", {"patch": second_patch}),
                text_response("done"),
            ],
            "diagnose\n\n/undo 2\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
            timeout=30,
        )
        for name, content in (("a.txt", "one\n"), ("b.txt", "two\n")):
            with open(os.path.join(workspace, name)) as handle:
                self.assertEqual(handle.read(), content)
        b_line = result.stdout.index("[undo] reverted 1 hunk in b.txt.")
        a_line = result.stdout.index("[undo] reverted 1 hunk in a.txt.")
        self.assertLess(b_line, a_line)

    def test_undo_unlinks_a_created_file(self):
        # A create hunk's inverse is an unlink the journal itself owns:
        # the file the patch created disappears and the report says so.
        workspace = self.make_workspace({"app.txt": "alpha\n"})
        create_patch = (
            "new.txt\n"
            "<<<<<<< SEARCH\n"
            "=======\n"
            "created line\n"
            ">>>>>>> REPLACE\n"
        )
        result, _ = self.run_agent(
            [
                named_tool_response("search_replace", {"patch": create_patch}),
                text_response("done"),
            ],
            "diagnose\n\n/undo\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
            timeout=30,
        )
        self.assertFalse(os.path.exists(os.path.join(workspace, "new.txt")))
        self.assertIn("[undo] deleted new.txt.", result.stdout)

    def test_undo_on_an_empty_journal_says_so(self):
        result, _ = self.run_agent(
            [text_response("a")],
            "/undo\n\n/undo list\n\n/exit\n\n",
        )
        self.assertEqual(
            result.stdout.count(
                "[undo] nothing to revert: no search_replace patch has been applied this session."
            ),
            2,
        )

    def test_undo_count_past_the_depth_reverts_everything(self):
        # A count past the journal's depth is a request for everything:
        # the engine complies and reports the bound instead of refusing
        # the number.
        workspace = self.make_workspace({"app.txt": "alpha\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "alpha\n"
            "=======\n"
            "ALPHA\n"
            ">>>>>>> REPLACE\n"
        )
        result, _ = self.run_agent(
            [
                named_tool_response("search_replace", {"patch": patch}),
                text_response("done"),
            ],
            "diagnose\n\n/undo 5\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
            timeout=30,
        )
        self.assertIn(
            "[undo] the journal holds 1 entry; reverting all of them.", result.stdout
        )
        self.assertIn("[undo] reverted 1 hunk in app.txt.", result.stdout)
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "alpha\n")

    def test_undo_full_stack_reports_the_bound(self):
        # Nine patches overflow the eight-entry ring: the list reports
        # the bound, and reverting the whole visible stack leaves the
        # oldest edit beyond the journal's reach.
        workspace = self.make_workspace(
            {"app.txt": "".join(f"line{i}\n" for i in range(1, 10))}
        )
        responses = []
        for i in range(1, 10):
            responses.append(
                named_tool_response(
                    "search_replace",
                    {
                        "patch": (
                            "app.txt\n"
                            f"<<<<<<< SEARCH\n"
                            f"line{i}\n"
                            "=======\n"
                            f"LINE{i}\n"
                            ">>>>>>> REPLACE\n"
                        )
                    },
                )
            )
        responses.append(text_response("done"))
        result, _ = self.run_agent(
            responses,
            "diagnose\n\n/undo list\n\n/undo 8\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
            timeout=30,
        )
        self.assertIn(
            "[undo] stack holds the 8 most recent patches; older ones are git's to undo",
            result.stdout,
        )
        with open(os.path.join(workspace, "app.txt")) as handle:
            content = handle.read()
        # The oldest edit dropped off the ring and stays applied; the
        # eight entries within it revert.
        self.assertIn("LINE1\n", content)
        for i in range(2, 10):
            self.assertIn(f"line{i}\n", content)
            self.assertNotIn(f"LINE{i}\n", content)

    def test_undo_usage_error_for_bad_arguments(self):
        result, _ = self.run_agent(
            [text_response("a")],
            "/undo 0\n\n/undo word\n\n/undo 9999\n\n/exit\n\n",
        )
        self.assertEqual(result.stdout.count("[undo] usage: /undo [<n>|list]"), 3)

    def test_undo_refuses_after_a_shell_edit_and_names_the_file(self):
        # The journal owns only the search_replace channel: a shell edit
        # between the patch and /undo makes the inverse miss its SEARCH
        # context, the refusal names the file, the sibling entry still
        # reverts, and the run continues on the next prompt.
        workspace = self.make_workspace({"app.txt": "alpha\n", "other.txt": "one\n"})
        app_patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "alpha\n"
            "=======\n"
            "ALPHA\n"
            ">>>>>>> REPLACE\n"
        )
        other_patch = (
            "other.txt\n"
            "<<<<<<< SEARCH\n"
            "one\n"
            "=======\n"
            "ONE\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("search_replace", {"patch": app_patch}),
                named_tool_response("search_replace", {"patch": other_patch}),
                text_response("done"),
                text_response("carried on"),
            ],
            "diagnose\n\n! sed -i s/ALPHA/XXXX/ app.txt\n\n/undo 2\n\nnext\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
            timeout=30,
        )
        self.assertIn(
            "[undo] entry 2 could not be reverted: Error: SEARCH text of hunk 1 not found in app.txt",
            result.stdout,
        )
        self.assertIn("[undo] reverted 1 hunk in other.txt.", result.stdout)
        self.assertIn(
            "[undo] reverted 1 of 2; entries that refused stay applied — git is the full-fidelity undo.",
            result.stdout,
        )
        undid = [
            message["content"]
            for message in endpoint.requests[3]["messages"]
            if message.get("role") == "user"
            and (message.get("content") or "").startswith("HUMAN UNDID")
        ]
        self.assertEqual(len(undid), 1)
        self.assertIn("reverted the last 1 of 2 requested patches (other.txt)", undid[0])

    def test_undo_refuses_deletion_only_patches(self):
        # An empty REPLACE deleted lines, and no SEARCH/REPLACE patch can
        # put them back: the entry refuses naming the file, the deletion
        # stands, and the summary line points at git.
        workspace = self.make_workspace({"app.txt": "alpha\nbeta\n"})
        delete_patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "beta\n"
            "=======\n"
            ">>>>>>> REPLACE\n"
        )
        result, _ = self.run_agent(
            [
                named_tool_response("search_replace", {"patch": delete_patch}),
                text_response("done"),
            ],
            "diagnose\n\n/undo\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
            timeout=30,
        )
        self.assertIn(
            "[undo] entry 1 refused: the patch deleted lines from app.txt, and no SEARCH/REPLACE "
            "patch can put them back; resend those lines as an instruction instead.",
            result.stdout,
        )
        self.assertIn(
            "[undo] reverted 0 of 1; entries that refused stay applied — git is the full-fidelity undo.",
            result.stdout,
        )
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "alpha\n")


class BinaryTests(unittest.TestCase):
    def test_version_includes_build_metadata(self):
        version = subprocess.run(
            [EXECUTABLE, "--version"], text=True, capture_output=True, check=True
        ).stdout
        # The first line carries the build provenance; the lines after it
        # are the GNU-recommended license banner, pinned so the license
        # statement cannot drift from the GPL-3.0-or-later file tags.
        self.assertRegex(
            version,
            r"^ai 1\.0 \d{4}-\d{2}-\d{2} git-\S+\n"
            r"Copyright \(C\) \d{4} .+\n"
            r"License GPLv3\+: GNU GPL version 3 or later "
            r"<https://gnu\.org/licenses/gpl\.html>\n"
            r"This is free software: you are free to change and redistribute it\.\n"
            r"There is NO WARRANTY, to the extent permitted by law\.\n$",
        )
        tui_version = subprocess.run(
            [TUI_EXECUTABLE, "tui", "--version"], text=True, capture_output=True, check=True
        ).stdout
        self.assertRegex(tui_version, r"^ai tui 1\.0 \d{4}-\d{2}-\d{2} git-\S+\nCopyright")

    def test_static_nx_and_relro(self):
        executable = subprocess.run(
            ["file", EXECUTABLE], text=True, capture_output=True, check=True
        ).stdout
        program_headers = subprocess.run(
            ["readelf", "-lW", EXECUTABLE],
            text=True,
            capture_output=True,
            check=True,
        ).stdout
        self.assertIn("statically linked", executable)
        self.assertRegex(program_headers, r"GNU_STACK\s+.*RW")
        self.assertIn("GNU_RELRO", program_headers)


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
