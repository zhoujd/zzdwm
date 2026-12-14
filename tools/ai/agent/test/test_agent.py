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


ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXECUTABLE = os.path.join(ROOT, "ai")
TUI_EXECUTABLE = EXECUTABLE


def read_until(fd, marker, timeout):
    # Shared pty poller: accumulate output from the master side until
    # the marker shows up or the deadline passes; an OSError or EOF (the
    # agent exited) ends the wait early.
    data = b""
    deadline = time.time() + timeout
    while time.time() < deadline and marker not in data:
        ready, _, _ = select.select([fd], [], [], 0.05)
        if not ready:
            continue
        try:
            chunk = os.read(fd, 4096)
        except OSError:
            break
        if not chunk:
            break
        data += chunk
    return data


def stop_and_reap(process, grace=5):
    # Terminate and reap a spawned agent, killing it if it ignores the
    # term, so its Popen never still claims a running child.
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=grace)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def register_pty_cleanup(test, process, master):
    # Shared pty teardown: stop the agent, reap it, then close the
    # master. The close is best-effort because some tests close it
    # themselves before cleanup runs.
    def cleanup():
        stop_and_reap(process)
        try:
            os.close(master)
        except OSError:
            pass

    test.addCleanup(cleanup)


def register_reap_cleanup(test, process):
    # Belt and braces for spawns the test reaps itself on the happy
    # path: if a timeout or a failed assertion errors the test first,
    # stop and reap here too.
    def cleanup():
        stop_and_reap(process)

    test.addCleanup(cleanup)


def claim_pty_controlling_terminal():
    # Run the agent with the pty as its real controlling terminal:
    # setsid first (TIOCSCTTY only works in a session without one), then
    # claim fd 0, which Popen has already dup2'd the slave onto.
    os.setsid()
    fcntl.ioctl(0, termios.TIOCSCTTY, 0)


class ProgressTestResult(unittest.TextTestResult):
    interval_percent = 10

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.completed = 0
        self.next_percent = self.interval_percent

    def addSuccess(self, test):
        pass

    def stopTest(self, test):
        super().stopTest(test)
        self.completed += 1
        while self.completed * 100 >= self.next_percent * self.total:
            print(
                f"[progress] {self.completed}/{self.total} tests "
                f"({self.next_percent}%)",
                file=sys.stderr,
                flush=True,
            )
            self.next_percent += self.interval_percent


class ProgressTestRunner(unittest.TextTestRunner):
    resultclass = ProgressTestResult

    def run(self, test):
        self.resultclass.total = test.countTestCases()
        return super().run(test)


def quiet_tmux_kill_session(server):
    subprocess.run(
        ["tmux", "kill-session", "-t", server],
        check=False,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def quiet_tmux_kill_server():
    subprocess.run(
        ["tmux", "kill-server"],
        check=False,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


class Endpoint:
    def __init__(self, responses, delay=0, summarize_response=None, summarize_delay=0):
        self.responses = list(responses)
        self.delay = delay
        # A canned reply for the internal compaction request, so a window
        # that fills mid-script folds without eating a scripted response.
        self.summarize_response = summarize_response
        # A separate hold for that reply: the fold hangs long enough for
        # the interrupt gesture to land while chat replies stay fast.
        self.summarize_delay = summarize_delay
        self.requests = []
        self.raw_requests = []
        self.lock = threading.Lock()
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.socket.bind(("127.0.0.1", 0))
        self.socket.listen(8)
        self.port = self.socket.getsockname()[1]
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def close(self):
        self.socket.close()
        self.thread.join(timeout=2)

    def serve(self):
        while True:
            try:
                client, _ = self.socket.accept()
            except OSError:
                return
            threading.Thread(target=self.handle, args=(client,), daemon=True).start()

    def handle(self, client):
        with client:
            request = b""
            while b"\r\n\r\n" not in request:
                chunk = client.recv(4096)
                if not chunk:
                    return
                request += chunk
            headers, body = request.split(b"\r\n\r\n", 1)
            length = int(
                next(
                    line.split(b":", 1)[1]
                    for line in headers.split(b"\r\n")
                    if line.lower().startswith(b"content-length:")
                )
            )
            while len(body) < length:
                chunk = client.recv(length - len(body))
                if not chunk:
                    return
                body += chunk
            try:
                with self.lock:
                    self.raw_requests.append(body)
                    request = json.loads(self.raw_requests[-1])
                    self.requests.append(request)
                    is_summarize = (
                        self.summarize_response is not None
                        and request.get("messages")
                        and request["messages"][0]["role"] == "system"
                        and "running summary" in request["messages"][0]["content"]
                    )
                    if is_summarize:
                        response = self.summarize_response
                    else:
                        response = self.responses.pop(0)
            except (ValueError, IndexError):
                return
            time.sleep(self.summarize_delay if is_summarize else self.delay)
            try:
                if isinstance(response, bytes):
                    client.sendall(response)
                    return
                if isinstance(response, SlowResponse):
                    response.send(client)
                    return
                payload = json.dumps(response, separators=(",", ":")).encode()
                client.sendall(
                    b"HTTP/1.1 200 OK\r\n"
                    b"Content-Type: application/json\r\n"
                    b"Transfer-Encoding: chunked\r\n"
                    b"Connection: close\r\n\r\n"
                )
                client.sendall(
                    f"{len(payload):x}".encode()
                    + b"\r\n"
                    + payload
                    + b"\r\n0\r\n\r\n"
                )
                client.shutdown(socket.SHUT_WR)
            except (BrokenPipeError, ConnectionResetError):
                # A slow reply can outlive the agent's patience: the
                # timeout and heartbeat tests make the client hang up
                # mid-trickle on purpose, so a dead-socket send is an
                # expected way for the reply to end, not an error.
                pass


def tool_response(command, call_id="call-1", name="run_terminal_command"):
    return {
        "choices": [
            {
                "message": {
                    "role": "assistant",
                    "content": None,
                    "tool_calls": [
                        {
                            "type": "function",
                            "id": call_id,
                            "function": {
                                "name": name,
                                "arguments": json.dumps({"command": command}),
                            },
                        }
                    ],
                }
            }
        ]
    }


def named_tool_response(name, arguments, call_id="call-tool"):
    return {
        "choices": [
            {
                "message": {
                    "role": "assistant",
                    "content": None,
                    "tool_calls": [
                        {
                            "type": "function",
                            "id": call_id,
                            "function": {"name": name, "arguments": json.dumps(arguments)},
                        }
                    ],
                }
            }
        ]
    }


def multi_task_response(pairs):
    """One assistant response issuing several task tool calls at once."""
    return {
        "choices": [
            {
                "message": {
                    "role": "assistant",
                    "content": None,
                    "tool_calls": [
                        {
                            "type": "function",
                            "id": call_id,
                            "function": {
                                "name": "task",
                                "arguments": json.dumps({"prompt": prompt}),
                            },
                        }
                        for call_id, prompt in pairs
                    ],
                }
            }
        ]
    }


def reads_response(indices):
    # One assistant message carrying several read_file calls: the agent
    # bounds a response at MAX_TOOL_CALLS calls, so a long run of scripted
    # reads arrives in batches of eight.
    return {
        "choices": [
            {
                "message": {
                    "role": "assistant",
                    "content": None,
                    "tool_calls": [
                        {
                            "type": "function",
                            "id": f"call-{index}",
                            "function": {
                                "name": "read_file",
                                "arguments": json.dumps(
                                    {"path": f"file-{index:02d}.txt"}
                                ),
                            },
                        }
                        for index in indices
                    ],
                }
            }
        ]
    }


def landlock_supported():
    try:
        major, minor = os.uname().release.split(".")[:2]
        return (int(major), int(minor)) >= (5, 13)
    except ValueError:
        return False


def text_response(content, prompt_tokens=None, completion_tokens=None):
    response = {"choices": [{"message": {"role": "assistant", "content": content}}]}
    if prompt_tokens is not None:
        response["usage"] = {
            "prompt_tokens": prompt_tokens,
            "completion_tokens": completion_tokens or 0,
            "total_tokens": prompt_tokens + (completion_tokens or 0),
        }
    return response


def sse_response(deltas=None, tool_call_deltas=None, usage=None, done=True, extra_lines=()):
    """Raw chunked SSE reply assembled from content or tool-call deltas."""
    events = []
    for delta in deltas or []:
        events.append({"choices": [{"index": 0, "delta": {"content": delta}}]})
    for delta in tool_call_deltas or []:
        events.append({"choices": [{"index": 0, "delta": {"tool_calls": [delta]}}]})
    if usage is not None:
        events.append({"choices": [], "usage": usage})
    lines = list(extra_lines)
    for event in events:
        lines.append("data: " + json.dumps(event, separators=(",", ":")))
    if done:
        lines.append("data: [DONE]")
    body = "".join(line + "\n\n" for line in lines).encode()
    chunks = b""
    while body:
        piece, body = body[:40], body[40:]
        chunks += f"{len(piece):x}".encode() + b"\r\n" + piece + b"\r\n"
    return (
        b"HTTP/1.1 200 OK\r\n"
        b"Content-Type: text/event-stream\r\n"
        b"Transfer-Encoding: chunked\r\n"
        b"Connection: close\r\n\r\n" + chunks + b"0\r\n\r\n"
    )


class SlowResponse:
    """SSE reply whose content events trickle out one per interval. An
    event may instead be a (text, seconds) pair, which holds the stream
    silent before that event so a test can place a timed gap mid-reply."""

    def __init__(self, events, interval=0.15):
        self.events = events
        self.interval = interval

    def send(self, client):
        client.sendall(
            b"HTTP/1.1 200 OK\r\n"
            b"Content-Type: text/event-stream\r\n"
            b"Transfer-Encoding: chunked\r\n"
            b"Connection: close\r\n\r\n"
        )
        for event in self.events:
            if isinstance(event, tuple):
                event, pause = event
            else:
                pause = self.interval
            time.sleep(pause)
            piece = (
                "data: "
                + json.dumps(
                    {"choices": [{"index": 0, "delta": {"content": event}}]},
                    separators=(",", ":"),
                )
                + "\n\n"
            ).encode()
            client.sendall(f"{len(piece):x}".encode() + b"\r\n" + piece + b"\r\n")
        client.sendall(b"0\r\n\r\n")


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


def task_state_response(arguments, call_id="call-tasks"):
    """A task_state tool call; the arguments ride as their JSON text."""
    return {
        "choices": [
            {
                "message": {
                    "role": "assistant",
                    "content": None,
                    "tool_calls": [
                        {
                            "type": "function",
                            "id": call_id,
                            "function": {
                                "name": "task_state",
                                "arguments": json.dumps(arguments),
                            },
                        }
                    ],
                }
            }
        ]
    }


class AgentTests(unittest.TestCase):
    def scratch_home(self):
        # Session transcripts live under $HOME/.ai/projects, so runs need
        # a HOME pinned to scratch exactly like the cwd: one home per
        # test, created lazily since not every test records a session,
        # registered for cleanup. Sharing it across the runs of one test
        # is what lets --continue find what an earlier run in the same
        # test saved.
        home = getattr(self, "_scratch_home", None)
        if home is None:
            home = tempfile.mkdtemp()
            self.addCleanup(shutil.rmtree, home, ignore_errors=True)
            self._scratch_home = home
        return home

    def session_store(self, workspace):
        # The store directory the agent derives for a workspace: HOME,
        # the projects level, and the slug — the workspace path with
        # every '/' turned into '-', the same rule the C side applies.
        return os.path.join(
            self.scratch_home(), ".ai", "projects", workspace.replace("/", "-")
        )

    def run_agent(
        self, responses, stdin="", full_access=False, command_timeout="2",
        tool_rounds=None, delay=0, cwd=None, exec_prompt=None, files=(),
        workspace=None,
        model=None,
        timeout_flag=None,
        flags=(),
        timeout=10,
        extra_env=None,
        url_host="127.0.0.1",
        summarize_response=None,
    ):
        endpoint = Endpoint(responses, delay, summarize_response)
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        if cwd is None:
            # Runs without an explicit workspace get a scratch cwd: the
            # tree stays clean and the session store slug — the workspace
            # the agent derives — stays test-private.
            scratch = tempfile.TemporaryDirectory()
            self.addCleanup(scratch.cleanup)
            cwd = scratch.name
        settings = {
            "AI_API_URL": f"http://{url_host}:{endpoint.port}/v1",
            "AI_TIMEOUT_SECONDS": "2",
            "AI_COMMAND_TIMEOUT_SECONDS": command_timeout,
            "PATH": os.environ["PATH"],
            # Sessions live under $HOME/.ai/projects, so every run gets
            # the per-test scratch home; an explicit extra_env HOME
            # still wins, the way the job-log and config tests need.
            "HOME": self.scratch_home(),
        }
        if tool_rounds is not None:
            settings["AI_TOOL_ROUNDS"] = tool_rounds
        if extra_env is not None:
            settings.update(extra_env)
        command = [EXECUTABLE]
        if workspace is not None:
            command.extend(["-C", workspace])
        if full_access:
            command.append("--full-access")
        if model is not None:
            command.extend(["-m", model])
        if timeout_flag is not None:
            command.extend(["-t", timeout_flag])
        command.extend(flags)
        for source in files:
            command.extend(["-f", source])
        if exec_prompt is not None:
            command.extend(["-exec", exec_prompt])
        return subprocess.run(
            command,
            input=stdin,
            text=True,
            capture_output=True,
            env=settings,
            cwd=cwd,
            timeout=timeout,
            check=True,
        ), endpoint

    def run_agent_raw(self, responses, args, cwd=None, input=b""):
        # Like run_agent, but stdout stays bytes: tool output that is not
        # UTF-8 at all would crash the text-mode decode of the capture
        # before the request-body assertions could run.
        endpoint = Endpoint(responses)
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        if cwd is None:
            scratch = tempfile.TemporaryDirectory()
            self.addCleanup(scratch.cleanup)
            cwd = scratch.name
        settings = {
            "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
            "AI_TIMEOUT_SECONDS": "2",
            "AI_COMMAND_TIMEOUT_SECONDS": "2",
            "PATH": os.environ["PATH"],
        }
        return subprocess.run(
            [EXECUTABLE, *args],
            input=input,
            capture_output=True,
            env=settings,
            cwd=cwd,
            timeout=10,
            check=True,
        ), endpoint

    def make_workspace(self, entries):
        workspace = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, workspace, ignore_errors=True)
        for name, content in entries.items():
            path = os.path.join(workspace, name)
            if content is None:
                os.makedirs(path, exist_ok=True)
                continue
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as handle:
                handle.write(content)
        return workspace

    def tool_replies(self, endpoint, request_index=1):
        return [
            message
            for message in endpoint.requests[request_index]["messages"]
            if message["role"] == "tool"
        ]

    def run_agent_later(self, responses, live, tail, **kwargs):
        endpoint = Endpoint(responses, kwargs.pop("delay", 0))
        self.addCleanup(endpoint.close)
        settings = {
            "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
            "AI_TIMEOUT_SECONDS": kwargs.pop("api_timeout", "2"),
            "AI_COMMAND_TIMEOUT_SECONDS": kwargs.pop(
                "command_timeout", "2"
            ),
            "PATH": os.environ["PATH"],
        }
        command = [EXECUTABLE]
        if kwargs.pop("full_access", False):
            command.append("--full-access")
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        process = subprocess.Popen(
            command,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env=settings,
            cwd=scratch.name,
        )
        register_reap_cleanup(self, process)
        process.stdin.write("diagnose\n\n")
        process.stdin.flush()
        time.sleep(kwargs.pop("live_delay", 0.5))
        process.stdin.write(live)
        process.stdin.flush()
        time.sleep(kwargs.pop("wait", 3.3))
        if tail:
            process.stdin.write(tail)
            process.stdin.flush()
        output, _ = process.communicate(timeout=10)
        return output, endpoint

    def test_allow_executes_and_continues(self):
        result, endpoint = self.run_agent(
            [tool_response("printf 'hello\\n'"), text_response("final answer")],
            "diagnose\n\na\n\n\n/exit\n\n",
        )
        self.assertIn("hello", result.stdout)
        self.assertIn("final answer", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)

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
        self.assertIn("Command output folds on screen (--quiet)", result.stdout)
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
        self.assertIn("[quiet mode is now OFF; command output streams in full]", result.stdout)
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

    def test_shell_mode_runs_command_and_records_context(self):
        result, endpoint = self.run_agent(
            [text_response("noted")],
            "!echo shell-ok\n\n!exit 3\n\nwhat happened\n\n/exit\n\n",
        )
        self.assertIn("[shell command]: echo shell-ok", result.stdout)
        self.assertIn("shell-ok", result.stdout)
        self.assertIn("[shell command completed] exit status 0", result.stdout)
        self.assertIn("[shell command completed] exit status 3", result.stdout)
        self.assertEqual(len(endpoint.requests), 1)
        shell_messages = [
            message
            for message in endpoint.requests[0]["messages"]
            if message["role"] == "user" and "<bash-input>" in message["content"]
        ]
        self.assertEqual(len(shell_messages), 2)
        first = shell_messages[0]["content"]
        self.assertIn("HUMAN SHELL COMMAND", first)
        self.assertIn("<bash-input>echo shell-ok</bash-input>", first)
        self.assertIn("shell-ok", first)
        self.assertIn("[exit status: 0]", first)
        self.assertEqual(
            endpoint.requests[0]["messages"][-1]["content"],
            "what happened",
        )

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

    def test_start_job_status_and_stop_round_trip(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": "echo job-output; sleep 30"}),
                named_tool_response("job_status", {"id": 1}),
                named_tool_response("stop_job", {"id": 1}),
                text_response("done"),
            ],
            "watch the suite\n\n/exit\n\n",
            full_access=True,
            delay=0.3,
        )
        self.assertIn("[AI starts job]: echo job-output; sleep 30", result.stdout)
        self.assertIn("[job 1 started] log:", result.stdout)
        self.assertIn("[jobs] 1 running (longest", result.stdout)
        self.assertIn("[job 1] running", result.stdout)
        self.assertIn("job-output", result.stdout)
        self.assertIn("[job 1 stopped] status", result.stdout)
        self.assertIn("[jobs] none", result.stdout)
        status_reply = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("job 1: running", status_reply)
        self.assertIn("job-output", status_reply)
        stop_reply = self.tool_replies(endpoint, 3)[-1]["content"]
        self.assertIn("[job 1 stopped] exit status 143", stop_reply)
        self.assertIn("Log tail:", stop_reply)

    def test_job_log_tail_drops_older_bytes(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": "seq 1 50000; sleep 30"}),
                named_tool_response("job_status", {"id": 1}),
                named_tool_response("stop_job", {"id": 1}),
                text_response("done"),
            ],
            "watch\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
        )
        status_reply = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("first", status_reply)
        self.assertIn("bytes dropped]", status_reply)
        self.assertIn("[output tail]", status_reply)
        self.assertIn("50000", status_reply)

    def test_job_status_listing_shows_running_tail(self):
        # The no-id listing carries each running job's last log lines, so
        # polling it shows progress without remembering the id form — the
        # failure mode that once read a healthy suite as deadlocked.
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": "printf 'alpha\\nbeta\\n'; sleep 30"}),
                named_tool_response("job_status", {}),
                named_tool_response("stop_job", {"id": 1}),
                text_response("done"),
            ],
            "watch\n\n/exit\n\n",
            full_access=True,
            delay=0.4,
        )
        listing_reply = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("job 1: running", listing_reply)
        self.assertIn("beta", listing_reply)
        self.assertIn("    beta", result.stdout)
        self.assertIn("[job 1 stopped] status", result.stdout)
        self.assertIn("[jobs] none", result.stdout)

    def test_status_notices_start_on_fresh_line_after_log_tail(self):
        # A log tail without a trailing newline (pytest dots are the real
        # case) leaves the cursor mid-line; the next notice must step below
        # it instead of gluing to the tail.
        responses = [
            named_tool_response("start_job", {"command": "printf abcdef"}),
            named_tool_response("job_status", {"id": 1}),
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
        # "abcdef[AI request active]").
        self.assertNotIn("abcdef[AI request active]", result.stdout)
        self.assertIn("abcdef\n[AI request active]", result.stdout)

    def test_start_job_requires_approval(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": "sleep 30"}),
                text_response("done"),
            ],
            "go\n\nn\n/exit\n\n",
        )
        self.assertIn("[AI starts job]: sleep 30", result.stdout)
        self.assertNotIn("[job 1 started]", result.stdout)
        self.assertNotIn("[jobs] 1 running", result.stdout)
        self.assertIn("Job refused by the human.", self.tool_replies(endpoint, 1)[0]["content"])

    def test_stop_job_escalates_to_sigkill(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": "trap '' TERM; while :; do sleep 1; done"}),
                named_tool_response("stop_job", {"id": 1}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
            delay=0.3,
        )
        stop_reply = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("[job 1 stopped] exit status 137", stop_reply)

    def test_start_job_stdin_is_eof_not_agent_input(self):
        # The job child reads /dev/null, not the agent's stdin: a read
        # returns EOF at once, and the agent's own input is never stolen.
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": 'read -r v; echo "read:[$v]"'}),
                named_tool_response("job_status", {"id": 1}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
        )
        status_reply = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("read:[]", status_reply)
        self.assertIn("exit status 0", status_reply)
        self.assertIn("[bye]", result.stdout)

    def test_job_status_reports_job_control_stop_as_paused(self):
        # A job that stops itself with SIGSTOP surfaces as paused, and
        # agent exit still cleans it up.
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": "kill -STOP $$; sleep 30"}),
                named_tool_response("job_status", {"id": 1}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
        )
        status_reply = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("paused by a job-control signal", status_reply)
        self.assertIn("[job 1 paused] by signal", result.stdout)
        self.assertIn("[1 job stopped]", result.stdout)

    def test_stop_job_resumes_then_terminates_paused_job(self):
        # stop_job SIGCONTs a job-control-stopped child before SIGTERM so
        # it dies with 143 instead of lingering for the SIGKILL.
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": "kill -STOP $$; sleep 30"}),
                named_tool_response("stop_job", {"id": 1}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
            delay=0.5,
        )
        stop_reply = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("[job 1 stopped] exit status 143", stop_reply)

    def test_agent_exit_stops_running_jobs(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": "sleep 30"}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
        )
        self.assertIn("[1 job stopped]", result.stdout)
        self.assertIn("[bye]", result.stdout)

    def test_job_status_without_jobs(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("job_status", {}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
        )
        self.assertIn("[job status] no jobs", result.stdout)
        self.assertIn("No jobs have been started.", self.tool_replies(endpoint, 1)[0]["content"])

    def test_job_status_unknown_id(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("job_status", {"id": 9}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
        )
        self.assertIn("no job with id 9", self.tool_replies(endpoint, 1)[0]["content"])

    @unittest.skipUnless(landlock_supported(), "kernel predates Landlock")
    def test_start_job_landlock_confines_home_write(self):
        probe = os.path.join(os.environ["HOME"], "ai-landlock-probe")
        if os.path.exists(probe):
            os.unlink(probe)
        workspace = self.make_workspace({"keep": "x"})
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": "echo probe > $HOME/ai-landlock-probe; sleep 30"}),
                named_tool_response("job_status", {"id": 1}),
                named_tool_response("stop_job", {"id": 1}),
                text_response("done"),
            ],
            "go\n\na\n\na\n\n/exit\n\n",
            workspace=workspace,
            delay=0.5,
            extra_env={"HOME": os.environ["HOME"]},
        )
        status_reply = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("Permission denied", status_reply)
        self.assertFalse(os.path.exists(probe), "job wrote outside the workspace despite Landlock")

    def job_log_path(self, stdout):
        for line in stdout.splitlines():
            if line.startswith("[job 1 started] log: "):
                return line.split("log: ", 1)[1]
        self.fail("no job log path in agent output")

    def test_start_job_log_goes_to_tmp_without_session(self):
        # Unnamed runs keep their job logs out of the workspace entirely:
        # /tmp/ai-jobs-<user>/, one file per job named for its pid. The
        # test environment passes no USER, so the uid names the directory.
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": "echo tmp-job-output; sleep 30"}),
                named_tool_response("job_status", {"id": 1}),
                named_tool_response("stop_job", {"id": 1}),
                text_response("done"),
            ],
            "watch\n\n/exit\n\n",
            full_access=True,
            delay=0.3,
        )
        self.assertIn("[job 1 started] log: /tmp/ai-jobs-", result.stdout)
        self.assertNotIn(".ai/jobs", result.stdout)
        log_path = self.job_log_path(result.stdout)
        self.addCleanup(lambda: os.path.exists(log_path) and os.unlink(log_path))
        with open(log_path, encoding="utf-8") as handle:
            self.assertIn("tmp-job-output", handle.read())

    def test_start_job_log_follows_named_session_home(self):
        # A named session keeps its job logs with its history: under
        # $HOME/.ai/jobs/, prefixed with the session name.
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": "echo home-job-output; sleep 30"}),
                named_tool_response("job_status", {"id": 1}),
                named_tool_response("stop_job", {"id": 1}),
                text_response("done"),
            ],
            "watch\n\n/exit\n\n",
            full_access=True,
            delay=0.3,
            extra_env={"HOME": home},
            flags=("-S", "joblog"),
        )
        self.assertIn(f"[job 1 started] log: {home}/.ai/jobs/joblog-", result.stdout)
        log_path = self.job_log_path(result.stdout)
        with open(log_path, encoding="utf-8") as handle:
            self.assertIn("home-job-output", handle.read())

    def test_start_job_log_keeps_session_name_under_home(self):
        # A named session's job logs live beside its transcripts under
        # ~/.ai/jobs and keep the session prefix in the filename; /tmp is
        # the unnamed fallback only. The scratch home cleans them up with
        # everything else.
        result, endpoint = self.run_agent(
            [
                named_tool_response("start_job", {"command": "echo nohome-job-output; sleep 30"}),
                named_tool_response("job_status", {"id": 1}),
                named_tool_response("stop_job", {"id": 1}),
                text_response("done"),
            ],
            "watch\n\n/exit\n\n",
            full_access=True,
            delay=0.3,
            flags=("-S", "nohome"),
        )
        self.assertIn(f"[job 1 started] log: {self.scratch_home()}/.ai/jobs/", result.stdout)
        self.assertIn("/nohome-", result.stdout)
        log_path = self.job_log_path(result.stdout)
        with open(log_path, encoding="utf-8") as handle:
            self.assertIn("nohome-job-output", handle.read())

    def run_clean(self, args, home):
        # --clean never reaches the endpoint, so the invocation is a bare
        # subprocess: only PATH and the optional HOME go in, matching the
        # stripped environment job-log fallbacks are built for.
        env = {"PATH": os.environ["PATH"]}
        if home is not None:
            env["HOME"] = home
        return subprocess.run(
            [EXECUTABLE, *args],
            capture_output=True,
            text=True,
            env=env,
            timeout=10,
        )

    def make_job_log_dirs(self, home):
        # The /tmp directory is shared by every run of this uid, so sweep
        # it first: the cleaned count the binary prints must be exactly
        # what this test planted.
        tmp_jobs = f"/tmp/ai-jobs-{os.getuid()}"
        os.makedirs(tmp_jobs, exist_ok=True, mode=0o700)
        for name in os.listdir(tmp_jobs):
            if name.endswith(".log"):
                os.unlink(os.path.join(tmp_jobs, name))
        home_jobs = os.path.join(home, ".ai", "jobs")
        os.makedirs(home_jobs)
        return home_jobs, tmp_jobs

    def test_clean_removes_job_logs_in_both_locations(self):
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        home_jobs, tmp_jobs = self.make_job_log_dirs(home)
        for name in ("session-a-1.log", "session-b-2.log"):
            open(os.path.join(home_jobs, name), "w").close()
        open(os.path.join(home_jobs, "notes.txt"), "w").close()
        open(os.path.join(tmp_jobs, "3.log"), "w").close()
        result = self.run_clean(["--clean"], home)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stderr, "")
        self.assertIn("[3 job logs cleaned]", result.stdout)
        self.assertEqual(os.listdir(home_jobs), ["notes.txt"])
        self.assertEqual(os.listdir(tmp_jobs), [])

    def test_tui_clean_removes_job_logs(self):
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        home_jobs, tmp_jobs = self.make_job_log_dirs(home)
        open(os.path.join(home_jobs, "session-a-1.log"), "w").close()
        open(os.path.join(tmp_jobs, "2.log"), "w").close()
        result = self.run_clean(["tui", "--clean"], home)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stderr, "")
        self.assertIn("[2 job logs cleaned]", result.stdout)
        self.assertEqual(os.listdir(home_jobs), [])
        self.assertEqual(os.listdir(tmp_jobs), [])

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

    def test_one_shot_rejects_oversized_context(self):
        process = subprocess.run(
            [EXECUTABLE, "-exec", "diagnose"],
            input=b"x" * (64 * 1024 + 1),
            capture_output=True,
            timeout=5,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "PATH": os.environ["PATH"],
            },
        )
        self.assertEqual(process.returncode, 1)
        self.assertIn(
            b"one-shot context exceeds 65536 bytes", process.stdout + process.stderr
        )

    def test_workspace_scope_changes_working_directory(self):
        with tempfile.TemporaryDirectory() as workspace:
            marker = os.path.join(workspace, "marker")
            result, endpoint = self.run_agent(
                [tool_response("pwd"), text_response("done")],
                full_access=True,
                exec_prompt="where am I",
                workspace=workspace,
            )
            self.assertIn(workspace, result.stdout)
            self.assertIn(workspace, endpoint.requests[1]["messages"][-1]["content"])
            self.assertFalse(os.path.exists(marker))

    def test_workspace_scope_blocks_outside_absolute_path(self):
        with tempfile.TemporaryDirectory() as workspace:
            result, endpoint = self.run_agent(
                [
                    tool_response(f"touch {workspace}/outside"),
                    text_response("done"),
                ],
                full_access=True,
                exec_prompt="write outside",
                workspace=".",
            )
            self.assertIn("references a path outside the workspace scope", result.stdout)
            self.assertFalse(os.path.exists(os.path.join(workspace, "outside")))
            self.assertIn(
                "outside the workspace scope",
                endpoint.requests[1]["messages"][-1]["content"],
            )

    def test_startup_banner_reports_scoped_workspace(self):
        with tempfile.TemporaryDirectory() as workspace:
            resolved = os.path.realpath(workspace)
            result, endpoint = self.run_agent(
                [text_response("done")],
                "diagnose\n\n/exit\n\n",
                workspace=workspace,
            )
        self.assertIn(f"Workspace: {resolved} (scoped)", result.stdout)
        self.assertIn(
            f"Working directory: {resolved}", self.system_content(endpoint)
        )
        self.assertIn("scoped", self.system_content(endpoint))

    def test_startup_banner_reports_unrestricted_workspace(self):
        with tempfile.TemporaryDirectory() as workspace:
            resolved = os.path.realpath(workspace)
            result, endpoint = self.run_agent(
                [text_response("done")],
                "diagnose\n\n/exit\n\n",
                cwd=workspace,
            )
        self.assertIn(f"Workspace: {resolved} (unrestricted)", result.stdout)
        self.assertIn(
            f"Working directory: {resolved}", self.system_content(endpoint)
        )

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

    def test_attachment_command_lines_are_not_carriers(self):
        # /exit after /file (and after -f) must exit, not ship the command
        # line itself to the model with the file glued on.
        with tempfile.TemporaryDirectory() as workspace:
            source = os.path.join(workspace, "source.txt")
            with open(source, "w", encoding="utf-8") as handle:
                handle.write("attached <value>")
            result, endpoint = self.run_agent(
                [],
                "/file source.txt\n\n/exit\n\n",
                cwd=workspace,
            )
            self.assertEqual(len(endpoint.requests), 0)
            result, endpoint = self.run_agent(
                [],
                "/exit\n\n",
                cwd=workspace,
                files=("source.txt",),
            )
        self.assertEqual(len(endpoint.requests), 0)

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

    def test_one_shot_full_access_executes_without_prompt(self):
        result, endpoint = self.run_agent(
            [tool_response("printf 'automatic\\n'"), text_response("done")],
            full_access=True,
            exec_prompt="diagnose",
        )
        self.assertIn("automatic", result.stdout)
        self.assertIn("done", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)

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

    def test_utf8_output_is_preserved(self):
        result, endpoint = self.run_agent(
            [tool_response("printf '中文 UTF-8\\n'"), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
        )
        self.assertIn("中文 UTF-8", result.stdout)
        self.assertIn(
            "中文 UTF-8", endpoint.requests[1]["messages"][-1]["content"]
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

    def test_model_command_switches_model_for_next_request(self):
        result, endpoint = self.run_agent(
            [text_response("hi reply")],
            "/model other-model\n\nsay hi\n\n/exit\n\n",
            model="starting-model",
        )
        self.assertIn("[model is now other-model]", result.stdout)
        self.assertEqual(endpoint.requests[0]["model"], "other-model")

    def test_bare_model_command_reports_current_model(self):
        result, endpoint = self.run_agent(
            [text_response("unused")],
            "/model\n\n/exit\n\n",
            model="starting-model",
        )
        self.assertIn("[model: starting-model]", result.stdout)
        self.assertEqual(endpoint.requests, [])

    def test_model_command_rejects_over_long_name(self):
        result, endpoint = self.run_agent(
            [text_response("hi reply")],
            "/model " + "x" * 200 + "\n\nsay hi\n\n/exit\n\n",
            model="starting-model",
        )
        self.assertIn("model name must be shorter than", result.stdout)
        self.assertEqual(endpoint.requests[0]["model"], "starting-model")

    def test_help_lists_export_command(self):
        result, endpoint = self.run_agent(
            [text_response("unused")],
            "/help\n\n/exit\n\n",
        )
        self.assertIn(
            "/export [file]  write the conversation as Markdown", result.stdout
        )
        self.assertEqual(endpoint.requests, [])

    def test_export_command_writes_markdown_conversation(self):
        export_dir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, export_dir, ignore_errors=True)
        export_path = os.path.join(export_dir, "notes.md")
        result, endpoint = self.run_agent(
            [tool_response("printf 'tool-out\\n'"), text_response("done")],
            "list files\n\n/export " + export_path + "\n\n/exit\n\n",
            full_access=True,
        )
        self.assertIn("[export] wrote 4 messages to " + export_path, result.stdout)
        with open(export_path) as handle:
            content = handle.read()
        self.assertIn("## User", content)
        self.assertIn("list files", content)
        self.assertIn("## Assistant", content)
        self.assertIn("done", content)
        self.assertIn("### run_terminal_command", content)
        self.assertIn("tool-out", content)
        self.assertEqual(content.count("```"), 2)

    def test_export_defaults_to_conversation_md_without_session(self):
        workdir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, workdir, ignore_errors=True)
        result, endpoint = self.run_agent_raw(
            [text_response("hi reply")],
            [],
            cwd=workdir,
            input=b"say hi\n\n/export\n\n/exit\n\n",
        )
        self.assertIn(
            b"[export] wrote 2 messages to conversation.md", result.stdout
        )
        with open(os.path.join(workdir, "conversation.md")) as handle:
            content = handle.read()
        self.assertIn("## User", content)
        self.assertIn("say hi", content)
        self.assertIn("## Assistant", content)
        self.assertIn("hi reply", content)

    def test_export_without_conversation_writes_no_file(self):
        workdir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, workdir, ignore_errors=True)
        result, endpoint = self.run_agent_raw(
            [],
            [],
            cwd=workdir,
            input=b"/export\n\n/exit\n\n",
        )
        self.assertIn(b"[export] nothing to export yet", result.stdout)
        self.assertFalse(os.path.exists(os.path.join(workdir, "conversation.md")))

    def test_export_after_new_reports_empty_conversation(self):
        result, endpoint = self.run_agent(
            [text_response("done")],
            "say hi\n\n/new\n\n/export\n\n/exit\n\n",
        )
        self.assertIn("[export] nothing to export yet", result.stdout)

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

    def test_live_steering_tty_heartbeat_sits_above_the_typed_line(self):
        # The plain-terminal heartbeat used to print its counter on the very
        # row the steering input is being typed on: its \r overwrote the
        # typed text and the next typed characters overwrote the counter.
        # The counter now owns the row above the input line, refreshed in
        # place, and the first streamed content reclaims that row so the
        # answer starts below the intact input line.
        endpoint = Endpoint([SlowResponse([("late\n", 8)])])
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
        os.write(master, b"redirect the plan\r")
        output += read_until(master, b"[live steering active]", 10)
        # The 3s heartbeat reserves its row; the typed line echoes onto the
        # row below it instead of sharing the counter's.
        output += read_until(master, b"[waiting for the model... 3s]", 10)
        os.write(master, b"use smaller functions")
        # The 6s repaint must put the counter back on its own row and
        # re-echo the input line below it, not overwrite the typed text.
        output += read_until(master, b"[waiting for the model... 6s]", 10)
        # Content arrives when the 8s hold ends; it must reclaim the
        # heartbeat row before the response prints.
        output += read_until(master, b"[live steering queued]: use smaller functions", 15)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(
            b"\r\33[K[waiting for the model... 3s] \r\r\nuse smaller functions", output
        )
        self.assertIn(
            b"[waiting for the model... 6s] \r\33[1B\33[Kuse smaller functions", output
        )
        self.assertIn(b"\33[1A\33[Muse smaller functions", output)
        self.assertIn(b"[AI Response]", output)
        self.assertIn(b"late", output)

    def test_live_steering_tty_enter_reclaims_the_heartbeat_row(self):
        # Committing the steering line with Enter deletes the heartbeat row
        # above it first, so the counter does not stay stranded above the
        # transcript line that just committed.
        endpoint = Endpoint([text_response("done")], delay=4.5)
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
                "AI_TIMEOUT_SECONDS": "10",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = b""
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"redirect the plan\r")
        output += read_until(master, b"[live steering active]", 10)
        # The line is typed first, so the 3s heartbeat's first show must
        # re-echo it on the input row below the counter it reserves.
        os.write(master, b"use smaller functions")
        output += read_until(master, b"[waiting for the model... 3s]", 10)
        os.write(master, b"\r")
        output += read_until(master, b"[live steering queued]: use smaller functions", 10)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(
            b"\r\33[K[waiting for the model... 3s] \r\r\nuse smaller functions", output
        )
        self.assertIn(b"\33[1A\33[Muse smaller functions\r\r\n", output)
        self.assertIn(b"[AI Response]", output)
        self.assertIn(b"done", output)

    def test_tty_retry_notice_shares_the_heartbeat_row(self):
        # A retry notice printed straight from the request thread moved the
        # cursor underneath the heartbeat's row dance: the next repaint
        # climbed onto the wrong row, stacked extra counter rows, and ate
        # the notice itself. The notice now later-shows on the same status
        # row as the heartbeat, and later heartbeats repaint over it.
        class EmptyStreamAfter5s(SlowResponse):
            # SSE headers, five seconds of silence, then a close with no
            # events at all: an empty stream, which the retry loop treats
            # as transient and retries.
            def send(self, client):
                client.sendall(
                    b"HTTP/1.1 200 OK\r\n"
                    b"Content-Type: text/event-stream\r\n"
                    b"Transfer-Encoding: chunked\r\n"
                    b"Connection: close\r\n\r\n"
                )
                time.sleep(5)

        endpoint = Endpoint([EmptyStreamAfter5s([("late\n", 0)]), SlowResponse([("late\n", 4)])])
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
        os.write(master, b"hello\r")
        output += read_until(master, b"[waiting for the model... 3s]", 10)
        # The empty stream closes at 5s; the notice must appear as a
        # later-show repaint of that same row, not a new line.
        output += read_until(master, b"[retrying in 1s (attempt 2/5)]", 10)
        output += read_until(master, b"[AI request inactive]", 25)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        # The notice joined the status row: the later-show sequence, and a
        # heartbeat repaint after it on the same row.
        self.assertIn(b"\r\33[1A\33[K[retrying in 1s (attempt 2/5)]", output)
        notice = output.find(b"[retrying in 1s (attempt 2/5)]")
        beat = output.find(b"[waiting for the model... 6s]")
        self.assertGreater(beat, notice)
        self.assertIn(b"\r\33[1A\33[K[waiting for the model... 6s]", output)
        # No row stacking: between the first heartbeat and the response
        # header, the only newlines are the first show's row reserve and
        # the header's own break, and the row is deleted exactly once.
        start = output.find(b"[waiting for the model... 3s]")
        end = output.find(b"[AI Response]")
        window = output[start:end]
        self.assertGreater(end, 0)
        self.assertEqual(window.count(b"\r\n"), 2)
        self.assertEqual(window.count(b"\33[M"), 1)
        self.assertIn(b"late", output)
        self.assertIn(b"[AI Response]", output)

    def test_tty_error_line_survives_the_heartbeat_row_retries(self):
        # When every retry is exhausted, the final error line used to be
        # printed from the request thread straight into the heartbeat's
        # row dance: a later repaint erased it, or the exit's row delete
        # removed its row. The deferral keeps every refresh on the one
        # status row and lands the error line intact below the row delete.
        class EmptyStreamAfter5s(SlowResponse):
            def send(self, client):
                client.sendall(
                    b"HTTP/1.1 200 OK\r\n"
                    b"Content-Type: text/event-stream\r\n"
                    b"Transfer-Encoding: chunked\r\n"
                    b"Connection: close\r\n\r\n"
                )
                time.sleep(5)

        endpoint = Endpoint([EmptyStreamAfter5s([("late\n", 0)])])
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
                "AI_TIMEOUT_SECONDS": "60",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = b""
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"hello\r")
        output += read_until(master, b"[AI request inactive]", 45)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        # One status row for the whole wait: the only newlines in the window
        # are the first show's row reserve and the exit's line break below
        # the row delete, and that delete is the only one. Every heartbeat
        # and retry notice between them repaints the same row.
        start = output.find(b"[waiting for the model... 3s]")
        end = output.find(b"error: receive response")
        self.assertGreater(start, 0)
        self.assertGreater(end, start)
        window = output[start:end]
        self.assertEqual(window.count(b"\r\n"), 2)
        self.assertEqual(window.count(b"\33[M"), 1)
        self.assertGreaterEqual(window.count(b"[waiting for the model"), 3)
        self.assertGreaterEqual(window.count(b"[retrying"), 2)
        # The exit's single row delete sits right before the intact error
        # line, and the closing marker follows it with nothing interleaved.
        self.assertIn(b"\r\33[1A\33[M\r\nerror: receive response: Protocol error\r\n", output)
        self.assertIn(b"Protocol error\r\n[AI request inactive]", output)

    def test_tty_reconnect_heartbeat_names_a_down_network(self):
        # A refused endpoint is the network being down, not the model
        # thinking: the heartbeat names the wait a reconnect for as long
        # as the backoff runs, and so does every retry notice.
        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
        probe.close()
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={
                "AI_API_URL": f"http://127.0.0.1:{port}/v1",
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
        os.write(master, b"hello\r")
        output += read_until(master, b"[reconnecting... 3s]", 10)
        output += read_until(master, b"[AI request inactive]", 30)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(b"[reconnecting... 3s]", output)
        self.assertNotIn(b"[waiting for the model", output)
        self.assertGreaterEqual(output.count(b"[reconnecting in"), 2)
        self.assertIn(b"error: connect", output)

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

    def test_start_job_detaches_from_controlling_terminal(self):
        # The job child calls setsid(), so even when the agent itself owns
        # a controlling terminal, a job cannot open /dev/tty and steal it.
        # The preexec_fn hands the agent the pty as a real controlling
        # terminal; without that, a headless run has no ctty anywhere and
        # /dev/tty fails for every child, so the test could not tell a
        # detached job from an agent that never had a tty.
        endpoint = Endpoint(
            [
                named_tool_response(
                    "start_job",
                    {
                        "command": (
                            "if head -c 1 /dev/tty >/dev/null 2>&1; "
                            "then echo attached-tty; else echo detached-no-tty; fi"
                        )
                    },
                ),
                named_tool_response("job_status", {"id": 1}),
                text_response("all finished"),
            ],
            delay=0.5,
        )
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE, "--full-access"],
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
            preexec_fn=claim_pty_controlling_terminal,
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = b""
        output += read_until(master, b"[You]: ", 10)
        os.write(master, b"go\r")
        output += read_until(master, b"detached-no-tty", 15)
        output += read_until(master, b"all finished", 15)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        # The command text echoes both markers, so the tool result (log
        # tail only) is where the /dev/tty open failure shows up.
        status_reply = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("detached-no-tty", status_reply)
        self.assertNotIn("attached-tty", status_reply)
        self.assertIn("exit status 0", status_reply)
        self.assertIn(b"[bye]", output)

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
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(b"second line", output)
        messages = endpoint.requests[0]["messages"]
        user = next(m for m in messages if m["role"] == "user")
        self.assertIn("first line\nsecond line", user["content"])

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
        os.write(master, b"/exit\r")
        read_until(master, b"[bye]", 5)
        messages = endpoint.requests[0]["messages"]
        user = next(m for m in messages if m["role"] == "user")
        self.assertEqual(user["content"], "你")

    def test_editor_command_prints_edited_text(self):
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE, "editor"],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={"PATH": os.environ["PATH"]},
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = read_until(master, b"[Edit]: ", 10)
        os.write(master, "你好".encode())
        output += read_until(master, "你好".encode(), 5)
        os.write(master, b"\x7f")
        os.write(master, b"\r")
        deadline = time.time() + 5
        while time.time() < deadline:
            chunk = read_until(master, b"\n", 0.2)
            output += chunk
            if process.poll() is not None and not chunk:
                break
        self.assertEqual(process.poll(), 0)
        self.assertEqual(output.count("好".encode()), 1)
        self.assertTrue(output.rstrip().endswith("你".encode()))

    def test_editor_command_arrow_and_home_end_keys_move(self):
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE, "editor"],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={"PATH": os.environ["PATH"]},
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = read_until(master, b"[Edit]: ", 10)
        os.write(master, b"ab")
        output += read_until(master, b"ab", 5)
        os.write(master, b"\x1b[D")   # Left: cursor between "a" and "b"
        os.write(master, b"X")        # "aXb"
        os.write(master, b"\x1b[H")   # Home: cursor at line start
        os.write(master, b"Y")        # "YaXb"
        os.write(master, b"\x1b[C")   # Right: cursor past "a"
        os.write(master, b"\x1b[D")   # Left: cursor back before "a"
        os.write(master, b"\x1b[F")   # End: cursor after "b"
        os.write(master, b"\x1b[4~")  # End (tilde form): still after "b"
        os.write(master, b"!")
        os.write(master, b"\r")
        deadline = time.time() + 5
        while time.time() < deadline:
            chunk = read_until(master, b"\n", 0.2)
            output += chunk
            if process.poll() is not None and not chunk:
                break
        self.assertEqual(process.poll(), 0)
        self.assertTrue(output.rstrip().endswith("YaXb!".encode()))

    def test_editor_command_line_arrows_move_between_lines(self):
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE, "editor"],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={"PATH": os.environ["PATH"]},
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        output = read_until(master, b"[Edit]: ", 10)
        os.write(master, b"one")
        output += read_until(master, b"one", 5)
        os.write(master, b"\n")
        output += read_until(master, b"[....]: ", 5)
        os.write(master, b"two")
        output += read_until(master, b"two", 5)
        os.write(master, b"\x1b[A")  # Up: cursor to the end of "one"
        os.write(master, b"\x1bOD")  # Left (SS3 form): cursor after "on"
        os.write(master, b"!")
        os.write(master, b"\r")
        deadline = time.time() + 5
        while time.time() < deadline:
            chunk = read_until(master, b"\n", 0.2)
            output += chunk
            if process.poll() is not None and not chunk:
                break
        self.assertEqual(process.poll(), 0)
        # The pty translates each newline to CRLF on output.
        self.assertTrue(output.replace(b"\r\n", b"\n").rstrip()
                        .endswith("on!e\ntwo".encode()))

    def test_editor_command_eof_cancels_with_status_130(self):
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE, "editor"],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={"PATH": os.environ["PATH"]},
        )
        os.close(slave)
        self.addCleanup(process.wait, timeout=5)

        read_until(master, b"[Edit]: ", 10)
        os.close(master)
        self.assertEqual(process.wait(timeout=5), 130)

    def test_editor_help_lists_keys(self):
        result = subprocess.run(
            [EXECUTABLE, "editor", "--help"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stderr, "")
        for keys in ("C-J", "C-A / C-E", "C-B / C-F", "C-P / C-N",
                     "arrows / Home / End", "C-K", "C-W", "C-U"):
            self.assertIn(keys, result.stdout)
        self.assertIn("status 130", result.stdout)

        rejected = subprocess.run(
            [EXECUTABLE, "editor", "bogus"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(rejected.returncode, 2)
        self.assertIn("Usage: ai editor", rejected.stderr)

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
        environment = os.environ.copy()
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

    def test_malformed_tool_arguments_are_reported(self):
        response = {
            "choices": [
                {
                    "message": {
                        "role": "assistant",
                        "content": None,
                        "tool_calls": [
                            {
                                "id": "bad",
                                "type": "function",
                                "function": {
                                    "name": "run_terminal_command",
                                    "arguments": "{bad",
                                },
                            }
                        ],
                    }
                }
            ]
        }
        result, endpoint = self.run_agent(
            [response, text_response("done")],
            "diagnose\n\n\n/exit\n\n",
        )
        self.assertIn("malformed or missing tool arguments", result.stdout)
        self.assertIn(
            "malformed", endpoint.requests[1]["messages"][-1]["content"]
        )

    def test_task_state_records_and_pins_list(self):
        tasks = [
            {"id": 1, "title": "Reproduce the failure", "status": "done"},
            {"id": 2, "title": "Patch the parser"},
            {"id": 3, "title": "Run the suite", "depends": [2]},
        ]
        result, endpoint = self.run_agent(
            [task_state_response({"replace": tasks}), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
        )
        self.assertIn("[Task state updated]:", result.stdout)
        self.assertIn("Patch the parser", result.stdout)
        self.assertNotIn("[AI requests command]", result.stdout)  # no approval boundary
        tool_names = {tool["function"]["name"] for tool in endpoint.requests[0]["tools"]}
        self.assertEqual(
            tool_names,
            {
                "run_terminal_command",
                "read_file",
                "list_dir",
                "apply_patch",
                "task_state",
                "task",
                "start_job",
                "job_status",
                "stop_job",
                "memory",
            },
        )
        messages = endpoint.requests[1]["messages"]
        pinned = [
            message for message in messages
            if message["role"] == "system" and message["content"].startswith("TASK STATE")
        ]
        self.assertEqual(len(pinned), 1)
        # The pinned block rides last, after the window and every other
        # pinned block, so it stays the most current truth.
        self.assertIs(messages[-1], pinned[0])
        self.assertIn("2. pending     Patch the parser", pinned[0]["content"])
        self.assertIn("3. pending     Run the suite (blocked by: 2)", pinned[0]["content"])
        self.assertIn("Next actionable: 2", pinned[0]["content"])
        self.assertIn("(3 tasks: 1 done, 0 failed, 1 blocked)", pinned[0]["content"])
        calls = [
            call
            for message in messages
            if message.get("tool_calls")
            for call in message["tool_calls"]
        ]
        self.assertEqual(calls[0]["function"]["name"], "task_state")
        self.assertEqual(json.loads(calls[0]["function"]["arguments"]), {"replace": tasks})
        replies = [
            message for message in messages
            if message["role"] == "tool"
        ]
        self.assertIn("Task state updated; the pinned list now reads:", replies[0]["content"])
        self.assertIn("Run the suite", replies[0]["content"])

    def test_task_state_replaces_the_pinned_render_without_stale_tail(self):
        # tasks_render_body and tasks_state_json render into static
        # buffers, and a shorter re-render used to read past its own
        # end into the previous render's bytes: a long-then-short update
        # printed the old body's tail after the new one and logged the
        # old JSON tail into the _tasks record. A live session caught it
        # as "led, 5 blocked)" - the back half of "failed, 5 blocked)" -
        # below the new summary, so a shorter state must fully replace
        # the longer one everywhere it is rendered or recorded.
        long_state = {
            "replace": [
                {"id": 1, "title": "hold alpha", "depends": [7]},
                {"id": 2, "title": "hold beta", "depends": [1]},
                {"id": 3, "title": "hold gamma", "depends": [1]},
                {"id": 4, "title": "hold delta", "depends": [1]},
                {"id": 5, "title": "hold epsilon", "depends": [1]},
                {"id": 6, "title": "hold zeta", "depends": [1]},
                {"id": 7, "title": "finished", "status": "failed"},
            ]
        }
        short_state = {
            "replace": [
                {"id": 1, "title": "echo alpha", "status": "done"},
                {"id": 2, "title": "echo beta"},
            ]
        }
        workspace = self.make_workspace({})
        result, endpoint = self.run_agent(
            [task_state_response(long_state), task_state_response(short_state), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
            flags=("-S", "session"),
            timeout=30,
        )
        self.assertIn("Next actionable: 2 (2 tasks: 1 done, 0 failed, 0 blocked)", result.stdout)
        # The first state prints its own body once; a stale tail would
        # print the old summary a second time after the new one.
        self.assertEqual(result.stdout.count("every open task is blocked"), 1)
        self.assertEqual(result.stdout.count("(blocked by: 1)"), 5)
        records = [line for line in self.read_session(workspace) if line.get("role") == "_tasks"]
        self.assertEqual(len(records), 2)
        for record in records:
            parsed = json.loads(record["content"])
            self.assertIsInstance(parsed["tasks"], list)
        self.assertEqual(len(parsed["tasks"]), 2)
        self.assertEqual(parsed["tasks"][1]["title"], "echo beta")

    def test_task_state_clears_with_empty_replace(self):
        result, endpoint = self.run_agent(
            [
                task_state_response({"replace": [{"id": 1, "title": "Only step"}]}),
                task_state_response({"replace": []}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
        )
        self.assertIn("[Task state updated]:", result.stdout)
        self.assertIn("[Task state cleared]", result.stdout)
        self.assertNotIn(
            "TASK STATE",
            json.dumps(endpoint.requests[2]["messages"]),
        )
        replies = self.tool_replies(endpoint, 2)
        self.assertIn("Task state cleared.", replies[-1]["content"])

    def test_task_state_updates_mark_progress_and_add_tasks(self):
        initial = [
            {"id": 1, "title": "Reproduce the failure"},
            {"id": 2, "title": "Patch the parser", "depends": [1]},
        ]
        updates = [
            {"id": 1, "status": "done"},
            {"id": 3, "title": "Run the suite", "depends": [2]},
        ]
        result, endpoint = self.run_agent(
            [
                task_state_response({"replace": initial}),
                task_state_response({"updates": updates}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
        )
        self.assertIn("[Task state updated]:", result.stdout)
        pinned = [
            message for message in endpoint.requests[2]["messages"]
            if message["role"] == "system" and message["content"].startswith("TASK STATE")
        ]
        self.assertEqual(len(pinned), 1)
        body = pinned[0]["content"]
        self.assertIn("1. done        Reproduce the failure", body)
        self.assertIn("2. pending     Patch the parser", body)
        self.assertIn("3. pending     Run the suite (blocked by: 2)", body)
        self.assertIn("Next actionable: 2", body)
        self.assertIn("(3 tasks: 1 done, 0 failed, 1 blocked)", body)

    def test_task_state_rejects_dependency_cycle(self):
        tasks = [
            {"id": 1, "title": "First", "depends": [2]},
            {"id": 2, "title": "Second", "depends": [1]},
        ]
        result, endpoint = self.run_agent(
            [task_state_response({"replace": tasks}), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
        )
        self.assertIn("Error: task_state: dependency cycle through task 1", result.stdout)
        self.assertNotIn("TASK STATE", json.dumps(endpoint.requests[1]["messages"]))
        replies = self.tool_replies(endpoint)
        self.assertIn("dependency cycle through task 1", replies[0]["content"])

    def test_task_state_rejects_unknown_dependency(self):
        tasks = [{"id": 1, "title": "First", "depends": [9]}]
        result, endpoint = self.run_agent(
            [task_state_response({"replace": tasks}), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
        )
        self.assertIn(
            "Error: task_state: task 1: dependency 9 does not exist; "
            "add that task first or use replace",
            result.stdout,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn("dependency 9 does not exist", replies[0]["content"])

    def test_task_state_rejects_unknown_status(self):
        tasks = [{"id": 1, "title": "First", "status": "cancelled"}]
        result, endpoint = self.run_agent(
            [task_state_response({"replace": tasks}), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
        )
        self.assertIn(
            "Error: task_state: task 1: status must be pending, in_progress, done, or failed",
            result.stdout,
        )
        self.assertNotIn("TASK STATE", json.dumps(endpoint.requests[1]["messages"]))

    def test_task_state_is_logged_to_the_transcript(self):
        with tempfile.TemporaryDirectory() as workspace:
            self.run_agent(
                [
                    task_state_response(
                        {
                            "replace": [
                                {"id": 1, "title": "First"},
                                {"id": 2, "title": "Second", "depends": [1], "status": "in_progress"},
                            ]
                        }
                    ),
                    text_response("done"),
                ],
                "diagnose\n\n/exit\n\n",
                cwd=workspace,
                flags=("-S", "state"),
            )
            with open(
                os.path.join(self.session_store(workspace), "state.jsonl"),
                encoding="utf-8",
            ) as handle:
                saved = handle.read()
        records = [json.loads(line) for line in saved.splitlines()]
        tasks_records = [record for record in records if record.get("role") == "_tasks"]
        self.assertEqual(len(tasks_records), 1)
        self.assertEqual(
            json.loads(tasks_records[0]["content"]),
            {
                "tasks": [
                    {"id": 1, "title": "First", "status": "pending", "notes": ""},
                    {"id": 2, "title": "Second", "status": "in_progress", "depends": [1], "notes": ""},
                ]
            },
        )

    def test_task_state_notes_round_trip(self):
        tasks = [
            {"id": 1, "title": "Patch the parser", "notes": "parse_notes in tasks.c after parse_title"},
            {"id": 2, "title": "Run the suite", "depends": [1]},
        ]
        with tempfile.TemporaryDirectory() as workspace:
            result, endpoint = self.run_agent(
                [task_state_response({"replace": tasks}), text_response("done")],
                "diagnose\n\n/exit\n\n",
                cwd=workspace,
                flags=("-S", "notes"),
            )
            with open(
                os.path.join(self.session_store(workspace), "notes.jsonl"),
                encoding="utf-8",
            ) as handle:
                saved = handle.read()
        self.assertIn("[Task state updated]:", result.stdout)
        replies = self.tool_replies(endpoint)
        self.assertIn("Task state updated; the pinned list now reads:", replies[0]["content"])
        self.assertIn("notes: parse_notes in tasks.c after parse_title", replies[0]["content"])
        pinned = [
            message
            for message in endpoint.requests[1]["messages"]
            if message["role"] == "system" and message["content"].startswith("TASK STATE")
        ]
        self.assertEqual(len(pinned), 1)
        body = pinned[0]["content"]
        self.assertIn("1. pending     Patch the parser", body)
        self.assertIn("      notes: parse_notes in tasks.c after parse_title", body)
        # Only the task that carries notes renders a notes line.
        self.assertEqual(body.count("notes: "), 1)
        records = [json.loads(line) for line in saved.splitlines()]
        tasks_records = [record for record in records if record.get("role") == "_tasks"]
        self.assertEqual(len(tasks_records), 1)
        saved_tasks = json.loads(tasks_records[0]["content"])["tasks"]
        self.assertEqual(saved_tasks[0]["notes"], "parse_notes in tasks.c after parse_title")
        self.assertEqual(saved_tasks[1]["notes"], "")

    def test_task_state_updates_replace_and_clear_notes(self):
        result, endpoint = self.run_agent(
            [
                task_state_response(
                    {"replace": [{"id": 1, "title": "Patch the parser", "status": "done"}]}
                ),
                task_state_response(
                    {"updates": [{"id": 1, "notes": "fix the parse_notes call in tasks.c"}]}
                ),
                task_state_response({"updates": [{"id": 1, "notes": ""}]}),
                text_response("done"),
            ],
            "diagnose\n\n\n\n/exit\n\n",
        )
        self.assertIn("[Task state updated]:", result.stdout)
        pinned = [
            message
            for message in endpoint.requests[2]["messages"]
            if message["role"] == "system" and message["content"].startswith("TASK STATE")
        ]
        self.assertEqual(len(pinned), 1)
        self.assertIn("notes: fix the parse_notes call in tasks.c", pinned[0]["content"])
        final = [
            message
            for message in endpoint.requests[3]["messages"]
            if message["role"] == "system" and message["content"].startswith("TASK STATE")
        ]
        self.assertEqual(len(final), 1)
        # A notes-only update counts as a change and leaves other fields alone.
        self.assertIn("1. done        Patch the parser", final[0]["content"])
        self.assertNotIn("notes:", final[0]["content"])

    def test_task_state_whitespace_only_notes_clear(self):
        result, endpoint = self.run_agent(
            [
                task_state_response(
                    {"replace": [{"id": 1, "title": "Patch the parser", "status": "done"}]}
                ),
                task_state_response({"updates": [{"id": 1, "notes": "   "}]}),
                text_response("done"),
            ],
            "diagnose\n\n\n\n/exit\n\n",
        )
        self.assertIn("[Task state updated]:", result.stdout)
        final = [
            message
            for message in endpoint.requests[2]["messages"]
            if message["role"] == "system" and message["content"].startswith("TASK STATE")
        ]
        self.assertEqual(len(final), 1)
        # Whitespace-only notes clear the field exactly like an empty
        # string, and the rest of the task rides along untouched.
        self.assertIn("1. done        Patch the parser", final[0]["content"])
        self.assertNotIn("notes:", final[0]["content"])

    def test_task_state_pin_holds_a_max_size_task_list(self):
        # MAX_TASKS entries with near-limit titles and notes push the
        # render toward its ceiling; the pin must ride the next request
        # whole rather than fail. The notes arrive in update batches so
        # each call stays under the tool argument cap.
        tasks = [
            {
                "id": i,
                "title": "T%02d %s" % (i, "x" * 118),
                "status": "pending",
            }
            for i in range(1, 65)
        ]
        responses = [task_state_response({"replace": tasks})]
        for start in range(0, 64, 16):
            responses.append(
                task_state_response(
                    {
                        "updates": [
                            {"id": i, "notes": "n%02d %s" % (i, "y" * 480)}
                            for i in range(start + 1, start + 17)
                        ]
                    }
                )
            )
        responses.append(text_response("done"))
        result, endpoint = self.run_agent(responses, "diagnose\n\n\n\n/exit\n\n")
        self.assertIn("[Task state updated]:", result.stdout)
        self.assertNotIn("Error: task_state", result.stdout)
        pinned = [
            message
            for message in endpoint.requests[-1]["messages"]
            if message["role"] == "system" and message["content"].startswith("TASK STATE")
        ]
        self.assertEqual(len(pinned), 1)
        content = pinned[0]["content"]
        for probe in (1, 32, 64):
            self.assertIn("T%02d %s" % (probe, "x" * 118), content)
            self.assertIn("notes: n%02d" % probe, content)
        # Every entry rode along: the whole list, not a capped head.
        self.assertEqual(content.count("notes: n"), 64)

    def test_task_state_rejects_oversize_notes(self):
        tasks = [{"id": 1, "title": "Only step", "notes": "x" * 512}]
        result, endpoint = self.run_agent(
            [task_state_response({"replace": tasks}), text_response("done")],
            "diagnose\n\n/exit\n\n",
        )
        self.assertIn(
            "Error: task_state: task 1: the notes are longer than 511 bytes",
            result.stdout,
        )
        self.assertNotIn("TASK STATE", json.dumps(endpoint.requests[1]["messages"]))
        replies = self.tool_replies(endpoint)
        self.assertIn("the notes are longer than 511 bytes", replies[0]["content"])

    def test_task_state_rejects_non_string_notes(self):
        tasks = [{"id": 1, "title": "Only step", "notes": 7}]
        result, endpoint = self.run_agent(
            [task_state_response({"replace": tasks}), text_response("done")],
            "diagnose\n\n/exit\n\n",
        )
        self.assertIn("Error: task_state: task 1: notes must be a string", result.stdout)
        self.assertNotIn("TASK STATE", json.dumps(endpoint.requests[1]["messages"]))
        replies = self.tool_replies(endpoint)
        self.assertIn("notes must be a string", replies[0]["content"])

    def test_resume_restores_task_notes(self):
        with tempfile.TemporaryDirectory() as workspace:
            path = os.path.join(workspace, "custom.jsonl")
            with open(path, "w", encoding="utf-8") as handle:
                handle.write(
                    '{"role":"user","content":"start"}\n'
                    '{"role":"_tasks","content":"{\\"tasks\\":[{\\"id\\":1,\\"title\\":\\"First\\",'
                    '\\"status\\":\\"done\\",\\"notes\\":\\"parse_notes in tasks.c\\"}]}"}\n'
                    '{"role":"assistant","content":"recorded"}\n'
                )
            result, endpoint = self.run_agent(
                [text_response("done")],
                "next\n\n/exit\n\n",
                cwd=workspace,
                flags=("--resume", "custom.jsonl"),
            )
        self.assertIn("[session] resumed 2 messages from custom.jsonl", result.stdout)
        self.assertIn("[session] restored task state: 1 task(s)", result.stdout)
        system = self.system_content(endpoint)
        self.assertIn("TASK STATE", system)
        self.assertIn("1. done        First", system)
        self.assertIn("notes: parse_notes in tasks.c", system)

    def test_resume_replays_task_state_last_record_wins(self):
        with tempfile.TemporaryDirectory() as workspace:
            path = os.path.join(workspace, "custom.jsonl")
            with open(path, "w", encoding="utf-8") as handle:
                handle.write(
                    '{"role":"user","content":"start"}\n'
                    '{"role":"_tasks","content":"{\\"tasks\\":[{\\"id\\":1,\\"title\\":\\"First\\",'
                    '\\"status\\":\\"pending\\"},{\\"id\\":2,\\"title\\":\\"Second\\",'
                    '\\"status\\":\\"pending\\"}]}"}\n'
                    '{"role":"_tasks","content":"{\\"tasks\\":[{\\"id\\":1,\\"title\\":\\"First\\",'
                    '\\"status\\":\\"done\\"}]}"}\n'
                    '{"role":"assistant","content":"recorded"}\n'
                )
            result, endpoint = self.run_agent(
                [text_response("done")],
                "next\n\n/exit\n\n",
                cwd=workspace,
                flags=("--resume", "custom.jsonl"),
            )
        self.assertIn("[session] resumed 2 messages from custom.jsonl", result.stdout)
        self.assertIn("[session] restored task state: 1 task(s)", result.stdout)
        system = self.system_content(endpoint)
        self.assertIn("TASK STATE", system)
        self.assertIn("1. done        First", system)
        self.assertIn("All tasks are settled: 1 done, 0 failed.", system)
        self.assertNotIn("Second", system)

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

    def test_read_file_returns_numbered_lines_without_approval(self):
        workspace = self.make_workspace({"notes.txt": "alpha\nbeta\ngamma\n"})
        result, endpoint = self.run_agent(
            [named_tool_response("read_file", {"path": "notes.txt"}), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("[AI reads file]: notes.txt", result.stdout)
        self.assertIn("1\talpha", result.stdout)
        self.assertIn("3\tgamma", result.stdout)
        self.assertNotIn("[a]llow", result.stdout)
        replies = self.tool_replies(endpoint)
        self.assertIn("1\talpha", replies[0]["content"])
        self.assertIn("[file read: notes.txt, 3 lines]", replies[0]["content"])

    def test_read_file_honors_offset_and_limit(self):
        workspace = self.make_workspace({"lines.txt": "one\ntwo\nthree\nfour\nfive\n"})
        result, endpoint = self.run_agent(
            [
                named_tool_response(
                    "read_file", {"path": "lines.txt", "offset": 2, "limit": 2}
                ),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn("2\ttwo", replies[0]["content"])
        self.assertIn("3\tthree", replies[0]["content"])
        self.assertNotIn("1\tone", replies[0]["content"])
        self.assertNotIn("4\tfour", replies[0]["content"])
        self.assertIn("[file read: lines.txt, lines 2-3 of 5]", replies[0]["content"])

    def test_read_file_reports_missing_file(self):
        result, endpoint = self.run_agent(
            [named_tool_response("read_file", {"path": "absent.txt"}), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
        )
        replies = self.tool_replies(endpoint)
        self.assertIn("Error: cannot read absent.txt", replies[0]["content"])

    def test_read_file_refuses_paths_outside_workspace(self):
        workspace = self.make_workspace({"inside.txt": "data\n"})
        result, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"path": "../../etc/passwd"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "resolves outside the workspace scope", replies[0]["content"]
        )
        self.assertNotIn("root:", replies[0]["content"])

    def test_read_file_quotes_undecodable_bytes_for_the_model(self):
        # The endpoint decodes the request body as strict UTF-8, so a Latin-1
        # byte and a cut three-byte sequence in a file must ride in quoted
        # as \xNN notation, not raw: json.loads in the endpoint raises
        # exactly the "'utf-8' codec can't decode byte" that produces
        # HTTP 400, so a raw body never gets a second round to assert on.
        workspace = self.make_workspace({})
        with open(os.path.join(workspace, "notes.txt"), "wb") as handle:
            handle.write(b"caf\xe9\n\xe4\xb8\n")
        result, endpoint = self.run_agent_raw(
            [named_tool_response("read_file", {"path": "notes.txt"}), text_response("done")],
            ["-C", workspace, "-e", "diagnose"],
        )
        self.assertIn(b"[AI reads file]: notes.txt", result.stdout)
        # The terminal echo keeps the raw bytes: the display is not the
        # request, and nothing is concealed on screen.
        self.assertIn(b"caf\xe9", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)
        # The strict decode is the failure the endpoint reported: it must
        # succeed on every request body the agent sends.
        endpoint.raw_requests[1].decode("utf-8")
        replies = self.tool_replies(endpoint)
        self.assertIn(r"caf\xe9", replies[0]["content"])
        self.assertIn(r"\xe4\xb8", replies[0]["content"])
        self.assertIn("[file read: notes.txt, 2 lines]", replies[0]["content"])

    def test_command_tail_cut_keeps_utf8_characters_whole(self):
        # The tool-result tail is bounded at a byte offset; a cut inside a
        # multi-byte character would quote the broken bytes as \xNN noise
        # even though the output is valid UTF-8.
        workspace = self.make_workspace({})
        with open(os.path.join(workspace, "big.txt"), "w") as handle:
            handle.write("€" * 1024 + "a")
        result, endpoint = self.run_agent(
            [tool_response("cat big.txt"), text_response("done")],
            full_access=True,
            exec_prompt="diagnose",
            workspace=workspace,
        )
        self.assertIn("€", result.stdout)
        replies = self.tool_replies(endpoint)
        content = replies[0]["content"]
        self.assertIn("[output tail]", content)
        self.assertTrue(content.endswith("€" * 1023 + "a"))
        self.assertNotIn("\\x", content)

    def test_resume_quotes_undecodable_bytes_from_legacy_session(self):
        # A transcript saved before the UTF-8 gate holds the raw bytes that
        # broke the endpoint; --resume must quote them instead of replaying
        # the failure into every later request.
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        log = os.path.join(scratch.name, "legacy.jsonl")
        with open(log, "wb") as handle:
            handle.write(b'{"role":"user","content":"caf\xe9 note"}\n')
        result, endpoint = self.run_agent(
            [text_response("done")],
            exec_prompt="continue",
            flags=["--resume", log],
            cwd=scratch.name,
        )
        self.assertIn("[session] resumed 1 messages", result.stdout)
        endpoint.raw_requests[0].decode("utf-8")
        contents = [
            message["content"]
            for message in endpoint.requests[0]["messages"]
            if message["role"] == "user"
        ]
        self.assertIn("caf\\xe9 note", contents)

    def test_list_dir_reports_sorted_entries(self):
        workspace = self.make_workspace(
            {"zebra.txt": "0123456789\n", "apple": None, "mango.md": "x\n"}
        )
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("[AI lists dir]: .", result.stdout)
        replies = self.tool_replies(endpoint)
        # A default run records no transcript, so .ai/ is never created and
        # the listing holds only the three workspace files.
        self.assertIn("dir  -  apple/", replies[0]["content"])
        self.assertIn("file 11 zebra.txt", replies[0]["content"])
        self.assertIn("file 2 mango.md", replies[0]["content"])
        self.assertLess(
            replies[0]["content"].index("apple/"),
            replies[0]["content"].index("mango.md"),
        )
        self.assertLess(
            replies[0]["content"].index("mango.md"),
            replies[0]["content"].index("zebra.txt"),
        )
        self.assertIn("[dir listing: ., 3 entries]", replies[0]["content"])

    def pinned_ledger(self, request):
        for message in request["messages"]:
            if (
                message.get("role") == "system"
                and (message.get("content") or "").startswith("[read this session]")
            ):
                return message
        return None

    def test_read_ledger_pins_served_reads_into_later_requests(self):
        # Two scripted reads: the block rides every request after the read
        # it names, never the one before, and renders the ranges the way
        # the model asked for them.
        workspace = self.make_workspace(
            {"notes.txt": "alpha\nbeta\n", "lines.txt": "one\ntwo\nthree\n"}
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"path": "notes.txt"}),
                named_tool_response(
                    "read_file", {"path": "lines.txt", "offset": 2, "limit": 2}
                ),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIsNone(self.pinned_ledger(endpoint.requests[0]))
        first = self.pinned_ledger(endpoint.requests[1])
        self.assertIsNotNone(first)
        self.assertIn("notes.txt (full)", first["content"])
        self.assertNotIn("lines.txt", first["content"])
        second = self.pinned_ledger(endpoint.requests[2])
        self.assertIsNotNone(second)
        self.assertEqual(
            second["content"],
            "[read this session] notes.txt (full), lines.txt (offset 2, limit 2)"
            ". Do not read these again; earlier reads are folded into the summary.",
        )

    def pinned_patches(self, request):
        for message in request["messages"]:
            if (
                message.get("role") == "system"
                and (message.get("content") or "").startswith(
                    "[patches applied this session]"
                )
            ):
                return message
        return None

    def test_patch_worklog_pins_applied_patches_into_later_requests(self):
        # One applied patch: the block rides the request after the tool
        # result, naming the file, the hunk count, and the first line it
        # wrote so a later round need not re-read its own edit.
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
                named_tool_response("apply_patch", {"patch": patch}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
        )
        self.assertIn("[patch applied: 1 hunk, +1 -1 lines] to app.txt", result.stdout)
        self.assertIsNone(self.pinned_patches(endpoint.requests[0]))
        block = self.pinned_patches(endpoint.requests[1])
        self.assertIsNotNone(block)
        self.assertIn("[patches applied this session] ", block["content"])
        self.assertIn("app.txt (1 hunk, first: ALPHA)", block["content"])

    def test_patch_worklog_truncates_a_wide_path_list_instead_of_dropping_it(self):
        # One apply_patch call touching many files joins a path list wider
        # than a ledger entry. The entry truncates with an ellipsis the way
        # `first` does instead of the patch vanishing from the worklog, and
        # the transcript line stores the same truncated string, so a resume
        # replays it as one entry rather than none.
        names = [f"wide-{index:02d}-abcdefghijklmnopqrstuvwxyz.txt" for index in range(12)]
        joined = ", ".join(names)
        self.assertGreater(len(joined), 384)
        truncated = f"{joined[:380]}..."
        self.assertLess(len(truncated), 384)
        workspace = self.make_workspace({name: "original\n" for name in names})
        patch = "".join(
            f"{name}\n"
            "<<<<<<< SEARCH\n"
            "original\n"
            "=======\n"
            f"changed {index:02d}\n"
            ">>>>>>> REPLACE\n"
            for index, name in enumerate(names)
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("apply_patch", {"patch": patch}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
            full_access=True,
            cwd=workspace,
            flags=("-S", "session"),
            timeout=30,
        )
        # The patch itself applied in full, to every file it named.
        self.assertIn("[patch applied: 12 hunks, +12 -12 lines] to wide-00", result.stdout)
        with open(os.path.join(workspace, names[0])) as handle:
            self.assertEqual(handle.read(), "changed 00\n")
        with open(os.path.join(workspace, names[-1])) as handle:
            self.assertEqual(handle.read(), "changed 11\n")
        self.assertIsNone(self.pinned_patches(endpoint.requests[0]))
        block = self.pinned_patches(endpoint.requests[1])
        self.assertIsNotNone(block)
        self.assertIn("[patches applied this session] ", block["content"])
        self.assertIn(f"{truncated} (12 hunks, first: changed 00)", block["content"])
        self.assertNotIn(joined, block["content"])
        # The transcript record stores the same truncated string, so what a
        # resume replays is the restored ledger's own entry.
        lines = self.read_session(workspace)
        patches = [line for line in lines if line.get("role") == "_patch"]
        self.assertEqual(len(patches), 1)
        record = patches[0]["content"]
        if isinstance(record, str):
            record = json.loads(record)
        self.assertEqual(record["path"], truncated)
        self.assertEqual(record["hunks"], 12)
        self.assertEqual(record["first"], "changed 00")
        result, endpoint = self.run_agent(
            [text_response("fresh reply")],
            "turn-02\n\n/exit\n\n",
            cwd=workspace,
            flags=("--continue",),
        )
        self.assertIn("[session] restored the patch worklog: 1 entry", result.stdout)
        block = self.pinned_patches(endpoint.requests[0])
        self.assertIsNotNone(block)
        self.assertIn(f"{truncated} (12 hunks, first: changed 00)", block["content"])

    def test_patch_worklog_dedups_a_reapplied_wide_path_list(self):
        # The stored entry for a wide patch is the truncated path list, so
        # a second apply touching the same files must match that stored
        # form and dedup instead of recording the patch twice. The repeat
        # rewrites each file with the line it now holds, so it applies
        # cleanly and would record an identical entry.
        names = [f"wide-{index:02d}-abcdefghijklmnopqrstuvwxyz.txt" for index in range(12)]
        workspace = self.make_workspace({name: "original\n" for name in names})
        change = "".join(
            f"{name}\n"
            "<<<<<<< SEARCH\n"
            "original\n"
            "=======\n"
            f"changed {index:02d}\n"
            ">>>>>>> REPLACE\n"
            for index, name in enumerate(names)
        )
        confirm = "".join(
            f"{name}\n"
            "<<<<<<< SEARCH\n"
            f"changed {index:02d}\n"
            "=======\n"
            f"changed {index:02d}\n"
            ">>>>>>> REPLACE\n"
            for index, name in enumerate(names)
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("apply_patch", {"patch": change}),
                named_tool_response("apply_patch", {"patch": confirm}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
            full_access=True,
            cwd=workspace,
            flags=("-S", "session"),
            timeout=30,
        )
        # Both applies succeeded; the files hold the changed content.
        self.assertEqual(result.stdout.count("[patch applied: 12 hunks"), 2)
        with open(os.path.join(workspace, names[0])) as handle:
            self.assertEqual(handle.read(), "changed 00\n")
        # Only one entry made it into the worklog and the transcript.
        lines = self.read_session(workspace)
        patches = [line for line in lines if line.get("role") == "_patch"]
        self.assertEqual(len(patches), 1)
        record = patches[0]["content"]
        if isinstance(record, str):
            record = json.loads(record)
        self.assertTrue(record["path"].endswith("..."))
        self.assertGreater(len(record["path"]), 380)
        block = self.pinned_patches(endpoint.requests[-1])
        self.assertIsNotNone(block)
        self.assertEqual(block["content"].count("(12 hunks, first: changed 00)"), 1)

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
                named_tool_response("apply_patch", {"patch": patch}),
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

    def test_patch_worklog_omits_first_line_for_pure_deletions(self):
        # A hunk whose replacement is empty has no first line to name, so
        # the entry records the path and hunk count alone.
        workspace = self.make_workspace({"gone.txt": "keep\ndrop me\nkeep\n"})
        patch = (
            "gone.txt\n"
            "<<<<<<< SEARCH\n"
            "drop me\n"
            "=======\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("apply_patch", {"patch": patch}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
        )
        self.assertIn("[patch applied: 1 hunk, +0 -1 lines] to gone.txt", result.stdout)
        block = self.pinned_patches(endpoint.requests[1])
        self.assertIsNotNone(block)
        self.assertIn("gone.txt (1 hunk)", block["content"])
        self.assertNotIn(", first:", block["content"])
        with open(os.path.join(workspace, "gone.txt")) as handle:
            self.assertEqual(handle.read(), "keep\nkeep\n")

    def test_patch_worklog_caps_entries_at_the_ledger_limit(self):
        # Fifty applied patches in batches of eight: the block keeps the
        # newest forty-eight and evicts the two oldest, the same caps the
        # read ledger uses.
        files = {f"file-{index:02d}.txt": "original\n" for index in range(50)}
        workspace = self.make_workspace(files)
        responses = []
        for start in range(0, 50, 8):
            calls = []
            for index in range(start, min(start + 8, 50)):
                patch = (
                    f"file-{index:02d}.txt\n"
                    "<<<<<<< SEARCH\n"
                    "original\n"
                    "=======\n"
                    f"change {index:02d}\n"
                    ">>>>>>> REPLACE\n"
                )
                calls.append(
                    {
                        "type": "function",
                        "id": f"call-{index}",
                        "function": {
                            "name": "apply_patch",
                            "arguments": json.dumps({"patch": patch}),
                        },
                    }
                )
            responses.append(
                {
                    "choices": [
                        {
                            "message": {
                                "role": "assistant",
                                "content": None,
                                "tool_calls": calls,
                            }
                        }
                    ]
                }
            )
        responses.append(text_response("done"))
        result, endpoint = self.run_agent(
            responses,
            "diagnose\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
            timeout=60,
            # Auto-compaction folds mid-run; routing the fold to a fixed
            # response keeps it from consuming a scripted patch batch.
            summarize_response=text_response("folded the patch worklog"),
        )
        self.assertEqual(
            result.stdout.count("[patch applied: 1 hunk, +1 -1 lines] to file-"), 50
        )
        block = None
        for request in endpoint.requests:
            candidate = self.pinned_patches(request)
            if candidate is not None:
                block = candidate
        self.assertIsNotNone(block)
        content = block["content"]
        self.assertEqual(content.count("(1 hunk, first: change "), 48)
        self.assertIn("file-02.txt (1 hunk, first: change 02)", content)
        self.assertIn("file-49.txt (1 hunk, first: change 49)", content)
        self.assertNotIn("file-00.txt", content)
        self.assertNotIn("file-01.txt", content)

    def test_session_replays_the_patch_worklog_on_continue(self):
        # Applied patches ride the transcript as _patch lines, so
        # --continue restores the worklog beside the read ledger.
        workspace = self.make_workspace(
            {"app.txt": "alpha\nbeta\n", "gone.txt": "keep\ndrop me\nkeep\n"}
        )
        keep_patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "alpha\n"
            "=======\n"
            "ALPHA\n"
            ">>>>>>> REPLACE\n"
        )
        drop_patch = (
            "gone.txt\n"
            "<<<<<<< SEARCH\n"
            "drop me\n"
            "=======\n"
            ">>>>>>> REPLACE\n"
        )
        self.run_agent(
            [
                named_tool_response("apply_patch", {"patch": keep_patch}),
                named_tool_response("apply_patch", {"patch": drop_patch}),
                text_response("answer-01"),
            ],
            "diagnose\n\n/exit\n\n",
            full_access=True,
            cwd=workspace,
            flags=("-S", "session"),
            timeout=30,
        )
        lines = self.read_session(workspace)
        patches = [line for line in lines if line.get("role") == "_patch"]
        self.assertEqual(len(patches), 2)
        records = []
        for line in patches:
            record = line["content"]
            if isinstance(record, str):
                record = json.loads(record)
            records.append(record)
        self.assertEqual(records[0]["path"], "app.txt")
        self.assertEqual(records[0]["hunks"], 1)
        self.assertEqual(records[0]["first"], "ALPHA")
        self.assertEqual(records[1]["path"], "gone.txt")
        self.assertEqual(records[1]["hunks"], 1)
        self.assertNotIn("first", records[1])
        result, endpoint = self.run_agent(
            [text_response("fresh reply")],
            "turn-02\n\n/exit\n\n",
            cwd=workspace,
            flags=("--continue",),
        )
        self.assertIn("[session] restored the patch worklog: 2 entries", result.stdout)
        block = self.pinned_patches(endpoint.requests[0])
        self.assertIsNotNone(block)
        self.assertIn("app.txt (1 hunk, first: ALPHA)", block["content"])
        self.assertIn("gone.txt (1 hunk)", block["content"])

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

    def test_read_ledger_caps_at_the_newest_48_entries(self):
        # Sixty scripted reads: the oldest twelve fall off. The window
        # fills mid-script, so compaction folds from a canned reply
        # instead of eating scripted responses.
        workspace = self.make_workspace(
            {f"file-{index:02d}.txt": "x\n" for index in range(60)}
        )
        responses = [
            reads_response(range(start, min(start + 8, 60)))
            for start in range(0, 60, 8)
        ]
        responses.append(text_response("done"))
        result, endpoint = self.run_agent(
            responses,
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
            summarize_response=text_response("folded the early reads"),
            timeout=30,
        )
        self.assertIn("done", result.stdout)
        ledger = self.pinned_ledger(endpoint.requests[-1])
        self.assertIsNotNone(ledger)
        self.assertEqual(ledger["content"].count("(full)"), 48)
        self.assertIn("file-12.txt (full)", ledger["content"])
        self.assertIn("file-59.txt (full)", ledger["content"])
        self.assertNotIn("file-11.txt", ledger["content"])

    def test_ledger_cap_evicts_before_appending(self):
        # A full ledger must make room before it stores the next entry:
        # appending at read_ledger[MAX_LEDGER] first wrote one entry past
        # the array, over whatever .bss follows it. A supervised run
        # caught it as "compacted ×1145128275" - path bytes sitting in
        # the compaction counter - so the usage line's compaction count
        # must match the compactions the run itself printed.
        workspace = self.make_workspace(
            {f"file-{index:02d}.txt": "x\n" for index in range(60)}
        )
        responses = [
            reads_response(range(start, min(start + 8, 60)))
            for start in range(0, 60, 8)
        ]
        responses.append(text_response("done"))
        result, endpoint = self.run_agent(
            responses,
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
            summarize_response=text_response("folded the early reads"),
            timeout=30,
        )
        self.assertIn("done", result.stdout)
        folded = result.stdout.count("[context] Compacted")
        self.assertGreaterEqual(folded, 1)
        usage = [
            line
            for line in result.stdout.splitlines()
            if line.startswith("[usage]")
        ]
        self.assertEqual(len(usage), 1)
        tail = usage[0].split("compacted", 1)[1] if "compacted" in usage[0] else ""
        digits = "".join(character for character in tail if character.isdigit())
        self.assertNotEqual(digits, "")
        self.assertEqual(int(digits), folded)

    def test_read_ledger_stays_absent_without_file_reads(self):
        # A chat-shaped run pays no ledger overhead: no block in any
        # request, even after a terminal command and its approval round
        # ("a" below allows the command).
        result, endpoint = self.run_agent(
            [tool_response("true"), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
        )
        for request in endpoint.requests:
            self.assertIsNone(self.pinned_ledger(request))

    def test_command_reads_join_the_ledger(self):
        # Exploration runs through sed/grep/cat at least as readily as
        # through read_file, so a reader-led command pins the files it
        # named, with the command segment as the entry's shape.
        workspace = self.make_workspace({"notes.txt": "alpha\nbeta\n"})
        result, endpoint = self.run_agent(
            [tool_response("sed -n '1,1p' notes.txt"), text_response("done")],
            full_access=True,
            exec_prompt="diagnose",
            workspace=workspace,
        )
        self.assertIn("alpha", result.stdout)
        self.assertIsNone(self.pinned_ledger(endpoint.requests[0]))
        ledger = self.pinned_ledger(endpoint.requests[1])
        self.assertIsNotNone(ledger)
        self.assertEqual(
            ledger["content"],
            "[read this session] notes.txt (cmd: sed -n '1,1p' notes.txt)"
            ". Do not read these again; earlier reads are folded into the summary.",
        )

    def test_command_reads_follow_chained_segments(self):
        # A &&/;/|-chain scans each segment for its own reader word, so
        # the cd half contributes nothing and the grep half pins its file.
        workspace = self.make_workspace({"notes.txt": "intro line\n"})
        chained = f"cd {workspace} && grep -n intro notes.txt"
        result, endpoint = self.run_agent(
            [tool_response(chained), text_response("done")],
            full_access=True,
            exec_prompt="diagnose",
            workspace=workspace,
        )
        self.assertIn("intro", result.stdout)
        ledger = self.pinned_ledger(endpoint.requests[1])
        self.assertIsNotNone(ledger)
        self.assertIn("notes.txt (cmd: grep -n intro notes.txt)", ledger["content"])

    def test_command_reads_join_from_rg_and_awk(self):
        # rg leads exploration now and an awk program reads the files it
        # names just the same, so both pin those paths while the pattern
        # and program words fall to the stat() check.
        workspace = self.make_workspace({"notes.txt": "alpha\nbeta\n", "marks.txt": "gamma\n"})
        result, endpoint = self.run_agent(
            [
                tool_response("rg -n alpha notes.txt"),
                tool_response("awk '{print $1}' marks.txt"),
                text_response("done"),
            ],
            full_access=True,
            exec_prompt="diagnose",
            workspace=workspace,
        )
        self.assertIn("alpha", result.stdout)
        ledger = self.pinned_ledger(endpoint.requests[1])
        self.assertIsNotNone(ledger)
        self.assertIn("notes.txt (cmd: rg -n alpha notes.txt)", ledger["content"])
        ledger = self.pinned_ledger(endpoint.requests[2])
        self.assertIsNotNone(ledger)
        self.assertIn("marks.txt (cmd: awk '{print $1}' marks.txt)", ledger["content"])
        self.assertIn("notes.txt (cmd: rg -n alpha notes.txt)", ledger["content"])

    def test_command_reads_skip_non_reading_commands(self):
        # Only a reader-led segment notes files: flags, arguments, and
        # writer-shaped commands never touch the ledger, and a reader
        # word appearing as an argument of echo pins nothing.
        workspace = self.make_workspace({"notes.txt": "alpha\n", "out.txt": ""})
        result, endpoint = self.run_agent(
            [
                tool_response("echo cat notes.txt; printf hi > out.txt"),
                text_response("done"),
            ],
            full_access=True,
            exec_prompt="diagnose",
            workspace=workspace,
        )
        self.assertIn("cat notes.txt", result.stdout)
        for request in endpoint.requests:
            self.assertIsNone(self.pinned_ledger(request))

    def test_session_replays_the_read_ledger_on_continue(self):
        # The ledger rides the transcript as _read lines, so --continue
        # restores it alongside the folded summary.
        workspace = self.make_workspace(
            {"notes.txt": "alpha\nbeta\n", "lines.txt": "one\ntwo\nthree\n"}
        )
        self.run_agent(
            [
                named_tool_response("read_file", {"path": "notes.txt"}),
                named_tool_response(
                    "read_file", {"path": "lines.txt", "offset": 2, "limit": 2}
                ),
                text_response("answer-01"),
                text_response("answer-02"),
                text_response("folded state"),
                text_response("answer-03"),
            ],
            "diagnose\n\nturn-02\n\n/compact\n\nturn-03\n\n/exit\n\n",
            cwd=workspace,
            flags=("-S", "session"),
            timeout=30,
        )
        lines = self.read_session(workspace)
        self.assertEqual(
            [line.get("role") for line in lines].count("_read"), 2
        )
        result, endpoint = self.run_agent(
            [text_response("fresh reply")],
            "turn-04\n\n/exit\n\n",
            cwd=workspace,
            flags=("--continue",),
        )
        self.assertIn(
            "[session] restored the read ledger: 2 entries", result.stdout
        )
        ledger = self.pinned_ledger(endpoint.requests[0])
        self.assertIsNotNone(ledger)
        self.assertIn("notes.txt (full)", ledger["content"])
        self.assertIn("lines.txt (offset 2, limit 2)", ledger["content"])

    def test_session_replays_command_reads_on_continue(self):
        # A command read rides the transcript with its segment in the
        # "cmd" field, so --continue restores it in the same rendered
        # shape it had live: the path plus the command that named it.
        workspace = self.make_workspace({"notes.txt": "alpha\nbeta\n"})
        self.run_agent(
            [tool_response("grep -n alpha notes.txt"), text_response("answer-01")],
            full_access=True,
            exec_prompt="diagnose",
            cwd=workspace,
            flags=("-S", "session"),
            timeout=30,
        )
        lines = self.read_session(workspace)
        reads = [line for line in lines if line.get("role") == "_read"]
        self.assertEqual(len(reads), 1)
        record = json.loads(reads[0]["content"])
        self.assertEqual(record["path"], "notes.txt")
        self.assertEqual(record["dir"], 0)
        self.assertEqual(record["cmd"], "grep -n alpha notes.txt")
        result, endpoint = self.run_agent(
            [text_response("fresh reply")],
            "turn-02\n\n/exit\n\n",
            cwd=workspace,
            flags=("--continue",),
        )
        self.assertIn(
            "[session] restored the read ledger: 1 entry", result.stdout
        )
        ledger = self.pinned_ledger(endpoint.requests[0])
        self.assertIsNotNone(ledger)
        self.assertEqual(
            ledger["content"],
            "[read this session] notes.txt (cmd: grep -n alpha notes.txt)"
            ". Do not read these again; earlier reads are folded into the summary.",
        )

    def test_patch_guidance_leads_with_a_worked_example(self):
        # The apply_patch description opens with a worked example, real
        # newlines and all: models imitate a shown form far more reliably
        # than they reconstruct one from prose.
        result, endpoint = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
        )
        tools = {
            tool["function"]["name"]: tool["function"]["description"]
            for tool in endpoint.requests[0]["tools"]
        }
        description = tools["apply_patch"]
        example = (
            "notes.txt\n"
            "<<<<<<< SEARCH\n"
            "intro line\n"
            "=======\n"
            "introduction line\n"
            ">>>>>>> REPLACE\n"
        )
        self.assertIn(example, description)
        self.assertLess(description.index(example), description.index("Copy the SEARCH lines"))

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
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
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

    def test_apply_patch_creates_file_with_empty_search(self):
        workspace = self.make_workspace({})
        patch = (
            "new.txt\n"
            "<<<<<<< SEARCH\n"
            "=======\n"
            "created line\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("[patch applied: 1 hunk, +1 -0 lines] to new.txt", result.stdout)
        with open(os.path.join(workspace, "new.txt")) as handle:
            self.assertEqual(handle.read(), "created line\n")

    def test_apply_patch_refusal_leaves_file_untouched(self):
        workspace = self.make_workspace({"app.txt": "original\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "original\n"
            "=======\n"
            "rewritten\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\nn\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("Patch refused by the human.", self.tool_replies(endpoint)[0]["content"])
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "original\n")

    def test_apply_patch_rejects_version_control_markers(self):
        # A REPLACE line that is itself a conflict marker means the model
        # copied a conflicted working file into its hunk; the rejection
        # names the hunk, the patch line, and the marker, and the file
        # keeps its original content.
        workspace = self.make_workspace({"app.txt": "keep\nold line\nkeep too\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "old line\n"
            "=======\n"
            "fixed line\n"
            "<<<<<<< HEAD\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        reply = self.tool_replies(endpoint)[0]["content"]
        self.assertIn("conflict marker", reply)
        self.assertIn("hunk 1", reply)
        self.assertIn("patch line 6", reply)
        self.assertIn("<<<<<<< HEAD", reply)
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "keep\nold line\nkeep too\n")

    def test_apply_patch_marker_lint_allows_patch_format_lines(self):
        # The block markers stay legal as content — documentation and
        # fixtures carry them — while a bare divider line is a marker.
        # (A literal ">>>>>>> REPLACE" line cannot be content at all: the
        # parser closes the hunk at the first one.)
        workspace = self.make_workspace({"app.txt": "keep\nold line\nkeep too\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "old line\n"
            "=======\n"
            "<<<<<<< SEARCH\n"
            "content\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn(
            "[patch applied: 1 hunk, +2 -1 lines] to app.txt", result.stdout
        )
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(
                handle.read(),
                "keep\n<<<<<<< SEARCH\ncontent\nkeep too\n",
            )
        divider_patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "content\n"
            "=======\n"
            "=======\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": divider_patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        reply = self.tool_replies(endpoint)[0]["content"]
        self.assertIn("conflict marker", reply)
        self.assertIn('"======="', reply)

    def test_apply_patch_rejects_codex_envelope(self):
        # The Codex patch envelope (*** Begin/End Patch, *** Update File:)
        # is rejected before the path preflight can mask it as an
        # unresolvable path: the error names the envelope and the
        # accepted SEARCH/REPLACE form, on screen and in the tool result
        # the model reads, and the file keeps its content. The rejection
        # happens before the approval gate, so no `a` answer is needed.
        workspace = self.make_workspace({"app.txt": "keep\nold line\nkeep too\n"})
        patch = (
            "*** Begin Patch\n"
            "*** Update File: app.txt\n"
            "@@\n"
            "-old line\n"
            "+fixed line\n"
            "*** End Patch\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("Patch rejected: the Codex envelope", result.stdout)
        reply = self.tool_replies(endpoint)[0]["content"]
        self.assertIn("Codex patch format", reply)
        self.assertIn('"*** Begin Patch"', reply)
        self.assertIn("SEARCH/REPLACE", reply)
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "keep\nold line\nkeep too\n")

    def test_apply_patch_codex_lint_allows_quoted_content(self):
        # Lines inside SEARCH/REPLACE blocks are content: a patch may
        # quote the Codex markers as data — documentation and the
        # reference script carry them — and still apply.
        workspace = self.make_workspace({"doc.md": "before\nquote here\nafter\n"})
        patch = (
            "doc.md\n"
            "<<<<<<< SEARCH\n"
            "quote here\n"
            "=======\n"
            "*** Begin Patch\n"
            "*** Update File: doc.md\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("[patch applied: 1 hunk, +2 -1 lines] to doc.md", result.stdout)
        with open(os.path.join(workspace, "doc.md")) as handle:
            self.assertEqual(
                handle.read(),
                "before\n*** Begin Patch\n*** Update File: doc.md\nafter\n",
            )

    def test_apply_patch_preflight_error_names_offending_path(self):
        # When the preflight blocks a path, the tool result the model
        # reads carries the offending line — an error the model cannot
        # localize is an error it resends verbatim.
        workspace = self.make_workspace({"app.txt": "keep\n"})
        patch = (
            "../outside.txt\n"
            "<<<<<<< SEARCH\n"
            "anything\n"
            "=======\n"
            "something\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("Patch blocked: ../outside.txt resolves outside", result.stdout)
        reply = self.tool_replies(endpoint)[0]["content"]
        self.assertIn("Error: ../outside.txt resolves outside", reply)
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "keep\n")

    def test_apply_patch_edits_file_with_multiline_search(self):
        # A SEARCH block spanning several lines must match the consecutive
        # file lines byte for byte, not just the first line.
        workspace = self.make_workspace({"app.txt": "keep\nalpha\nbeta\nkeep too\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "alpha\n"
            "beta\n"
            "=======\n"
            "ALPHA\n"
            "BETA\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "[patch applied: 1 hunk, +2 -2 lines] to app.txt", replies[0]["content"]
        )
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "keep\nALPHA\nBETA\nkeep too\n")

    def test_apply_patch_atomic_save_of_shrinking_file(self):
        # A patch whose result is shorter than the original must still land
        # whole: the temp-file plus rename path leaves neither partial
        # content nor a leftover .tmp.<pid> sibling behind.
        workspace = self.make_workspace(
            {"app.txt": "keep\nlong line one\nlong line two\nkeep too\n"}
        )
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "long line one\n"
            "long line two\n"
            "=======\n"
            "short\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "[patch applied: 1 hunk, +1 -2 lines] to app.txt", replies[0]["content"]
        )
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "keep\nshort\nkeep too\n")
        self.assertEqual(
            [name for name in os.listdir(workspace) if ".tmp." in name], []
        )

    def test_apply_patch_atomic_save_failure_keeps_original(self):
        # When the save cannot even create its temp file (here: a read-only
        # directory), the original bytes must survive byte for byte.
        if os.geteuid() == 0:
            self.skipTest("root bypasses directory permissions")
        workspace = self.make_workspace({"locked/app.txt": "alpha\nbeta\n"})
        locked = os.path.join(workspace, "locked")
        os.chmod(locked, 0o500)
        self.addCleanup(os.chmod, locked, 0o700)
        patch = (
            "locked/app.txt\n"
            "<<<<<<< SEARCH\n"
            "alpha\n"
            "=======\n"
            "ALPHA\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn("Error: cannot write", replies[0]["content"])
        with open(os.path.join(locked, "app.txt")) as handle:
            self.assertEqual(handle.read(), "alpha\nbeta\n")
        self.assertEqual(os.listdir(locked), ["app.txt"])

    def test_apply_patch_replaces_read_only_file_in_writable_dir(self):
        # rename() only needs write permission on the directory, so the
        # atomic save replaces an existing read-only (0444) target in a
        # writable directory. Intended widening: patch approval is the
        # real guard, and the original mode must survive the rename.
        workspace = self.make_workspace({"app.txt": "alpha\nbeta\n"})
        target = os.path.join(workspace, "app.txt")
        os.chmod(target, 0o444)
        self.addCleanup(os.chmod, target, 0o644)
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "alpha\n"
            "=======\n"
            "ALPHA\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "[patch applied: 1 hunk, +1 -1 lines] to app.txt", replies[0]["content"]
        )
        with open(target) as handle:
            self.assertEqual(handle.read(), "ALPHA\nbeta\n")
        self.assertEqual(os.stat(target).st_mode & 0o777, 0o444)
        self.assertEqual(
            [name for name in os.listdir(workspace) if ".tmp." in name], []
        )

    def test_apply_patch_reports_missing_search_text(self):
        workspace = self.make_workspace({"app.txt": "alpha\nbeta\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "missing line\n"
            "=======\n"
            "anything\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "SEARCH text of hunk 1 not found in app.txt", replies[0]["content"]
        )
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "alpha\nbeta\n")

    def test_apply_patch_missing_search_text_hints_at_whitespace(self):
        # The file indents with a tab while the patch indents with spaces;
        # the error must name the real line so the model can copy its bytes.
        workspace = self.make_workspace({"app.txt": "alpha\n\tint flag;\nbeta\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "       int flag;\n"
            "=======\n"
            "      int flag = 0;\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "matches line 2 except for whitespace", replies[0]["content"]
        )
        self.assertIn('the file has "\\tint flag;"', replies[0]["content"])
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "alpha\n\tint flag;\nbeta\n")

    def test_apply_patch_missing_search_text_hints_at_multiline_block(self):
        # A multi-line SEARCH that only differs in indentation still points
        # at where the block sits.
        workspace = self.make_workspace({"app.txt": "start\n\tif (x)\n\t\tdo ();\nend\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "  if (x)\n"
            "          do ();\n"
            "=======\n"
            "  if (x)\n"
            "\t\tdo ();\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "matches line 2 except for whitespace", replies[0]["content"]
        )
        self.assertIn('the file has "\\tif (x)"', replies[0]["content"])
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "start\n\tif (x)\n\t\tdo ();\nend\n")

    def test_apply_patch_reports_ambiguous_search_text(self):
        workspace = self.make_workspace({"dup.txt": "same\nsame\n"})
        patch = (
            "dup.txt\n"
            "<<<<<<< SEARCH\n"
            "same\n"
            "=======\n"
            "other\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "matches 2 locations in dup.txt", replies[0]["content"]
        )
        with open(os.path.join(workspace, "dup.txt")) as handle:
            self.assertEqual(handle.read(), "same\nsame\n")

    def test_apply_patch_failure_rolls_back_same_file_hunks(self):
        # An earlier hunk of the same file must not survive a later hunk's
        # failure, and the error must say the changes were rolled back.
        workspace = self.make_workspace({"app.txt": "alpha\nbeta\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "alpha\n"
            "=======\n"
            "ALPHA\n"
            ">>>>>>> REPLACE\n"
            "<<<<<<< SEARCH\n"
            "missing line\n"
            "=======\n"
            "anything\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "SEARCH text of hunk 2 not found in app.txt", replies[0]["content"]
        )
        self.assertIn(
            "Changes to app.txt were rolled back; resend all of its hunks.",
            replies[0]["content"],
        )
        self.assertNotIn("Files already patched", replies[0]["content"])
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "alpha\nbeta\n")

    def test_apply_patch_failure_keeps_earlier_files(self):
        # Files finished before the failure stay patched on disk; the
        # failing file's own applied hunk rolls back.
        workspace = self.make_workspace({"a.txt": "one\n", "b.txt": "two\n"})
        patch = (
            "a.txt\n"
            "<<<<<<< SEARCH\n"
            "one\n"
            "=======\n"
            "ONE\n"
            ">>>>>>> REPLACE\n"
            "b.txt\n"
            "<<<<<<< SEARCH\n"
            "two\n"
            "=======\n"
            "TWO\n"
            ">>>>>>> REPLACE\n"
            "<<<<<<< SEARCH\n"
            "missing line\n"
            "=======\n"
            "anything\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "SEARCH text of hunk 3 not found in b.txt", replies[0]["content"]
        )
        self.assertIn("Files already patched: a.txt.", replies[0]["content"])
        self.assertIn(
            "Changes to b.txt were rolled back; resend all of its hunks.",
            replies[0]["content"],
        )
        with open(os.path.join(workspace, "a.txt")) as handle:
            self.assertEqual(handle.read(), "ONE\n")
        with open(os.path.join(workspace, "b.txt")) as handle:
            self.assertEqual(handle.read(), "two\n")

    def test_apply_patch_blocks_outside_workspace_even_with_full_access(self):
        outer = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, outer, ignore_errors=True)
        workspace = os.path.join(outer, "ws")
        os.makedirs(workspace)
        with open(os.path.join(outer, "outside.txt"), "w") as handle:
            handle.write("untouched\n")
        patch = (
            "../outside.txt\n"
            "<<<<<<< SEARCH\n"
            "=======\n"
            "escaped\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\n/exit\n\n",
            workspace=workspace,
            full_access=True,
        )
        self.assertIn("Patch blocked:", result.stdout)
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "Error: ../outside.txt resolves outside the workspace scope",
            replies[0]["content"],
        )
        with open(os.path.join(outer, "outside.txt")) as handle:
            self.assertEqual(handle.read(), "untouched\n")

    def test_apply_patch_auto_applies_with_full_access(self):
        workspace = self.make_workspace({"app.txt": "before\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "before\n"
            "=======\n"
            "after\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\n/exit\n\n",
            workspace=workspace,
            full_access=True,
        )
        self.assertEqual(result.stdout.count("[a]llow"), 0)
        self.assertIn("[patch applied: 1 hunk, +1 -1 lines] to app.txt", result.stdout)
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "after\n")

    def test_file_tools_do_not_follow_symlinks_outside_workspace(self):
        outer = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, outer, ignore_errors=True)
        workspace = os.path.join(outer, "ws")
        os.makedirs(workspace)
        secret = os.path.join(outer, "secret.txt")
        with open(secret, "w") as handle:
            handle.write("classified\n")
        os.symlink(secret, os.path.join(workspace, "leak.txt"))
        result, endpoint = self.run_agent(
            [named_tool_response("read_file", {"path": "leak.txt"}), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "leak.txt resolves outside the workspace scope", replies[0]["content"]
        )
        self.assertNotIn("classified", replies[0]["content"])
        patch = (
            "leak.txt\n"
            "<<<<<<< SEARCH\n"
            "classified\n"
            "=======\n"
            "leaked\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("apply_patch", {"patch": patch}), text_response("done")],
            "diagnose\n\n/exit\n\n",
            workspace=workspace,
            full_access=True,
        )
        self.assertIn("Patch blocked: leak.txt", result.stdout)
        with open(secret) as handle:
            self.assertEqual(handle.read(), "classified\n")

    def test_unsupported_tool_error_lists_available_tools(self):
        result, endpoint = self.run_agent(
            [named_tool_response("run_command", {"command": "ls"}), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "Error: unsupported tool; use run_terminal_command, read_file, list_dir, "
            "apply_patch, task_state, task, start_job, job_status, stop_job, "
            "or a plugin tool.",
            replies[0]["content"],
        )

    def test_task_state_without_object_arguments_is_rejected_visibly(self):
        response = {
            "choices": [
                {
                    "message": {
                        "role": "assistant",
                        "content": None,
                        "tool_calls": [
                            {
                                "type": "function",
                                "id": "call-tasks",
                                "function": {"name": "task_state", "arguments": "[]"},
                            }
                        ],
                    }
                }
            ]
        }
        result, endpoint = self.run_agent(
            [response, text_response("done")],
            "diagnose\n\n\n/exit\n\n",
        )
        self.assertIn("malformed or missing tool arguments", result.stdout)
        self.assertNotIn("TASK STATE", json.dumps(endpoint.requests[1]["messages"]))
        replies = [
            message for message in endpoint.requests[1]["messages"]
            if message["role"] == "tool"
        ]
        self.assertEqual(replies[0]["name"], "task_state")
        self.assertIn("malformed", replies[0]["content"])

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

    def run_terminal_one_shot(self, no_color=False):
        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        master, slave = pty.openpty()
        environment = {
            "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
            "AI_TIMEOUT_SECONDS": "2",
            "TERM": "xterm",
            "PATH": os.environ["PATH"],
        }
        if no_color:
            environment["NO_COLOR"] = ""
        process = subprocess.Popen(
            [EXECUTABLE, "-e", "diagnose"],
            stdin=subprocess.DEVNULL,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env=environment,
        )
        os.close(slave)
        self.addCleanup(os.close, master)
        process.wait(timeout=5)
        output = b""
        while True:
            try:
                chunk = os.read(master, 4096)
            except OSError:
                break
            if not chunk:
                break
            output += chunk
        return output

    def test_terminal_structural_styling(self):
        output = self.run_terminal_one_shot()
        self.assertIn(b"\033[1;36m\r\n[AI Response]", output)
        self.assertIn(b"\033[0m", output)

    def test_no_color_disables_terminal_styling(self):
        output = self.run_terminal_one_shot(no_color=True)
        self.assertNotIn(b"\033[", output)

    def test_one_shot_api_timeout_exit_code(self):
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        port = listener.getsockname()[1]
        client = None

        def accept_client():
            nonlocal client
            client, _ = listener.accept()

        thread = threading.Thread(target=accept_client, daemon=True)
        thread.start()
        self.addCleanup(lambda: client.close() if client else None)
        self.addCleanup(listener.close)
        self.addCleanup(thread.join, timeout=2)
        process = subprocess.Popen(
            [EXECUTABLE, "-e", "diagnose"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env={
                "AI_API_URL": f"http://127.0.0.1:{port}/v1",
                "AI_TIMEOUT_SECONDS": "1",
                "PATH": os.environ["PATH"],
            },
        )
        register_reap_cleanup(self, process)
        output, _ = process.communicate(timeout=5)
        thread.join(timeout=2)
        # glibc says "Connection timed out", musl "Operation timed out".
        self.assertIn("timed out", output)
        self.assertEqual(process.returncode, 124)

    def test_one_shot_command_timeout_exit_code(self):
        endpoint = Endpoint([tool_response("sleep 3"), text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        process = subprocess.Popen(
            [EXECUTABLE, "--full-access", "-exec", "diagnose"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env={
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "1",
                "PATH": os.environ["PATH"],
            },
        )
        register_reap_cleanup(self, process)
        output, _ = process.communicate(timeout=5)
        self.assertIn("command timed out after 1 seconds", output)
        # A command timeout is a recoverable tool result, not a run
        # failure: the model sees it, answers, and the one-shot run
        # continues to a normal exit instead of dying at 124.
        self.assertIn("done", output)
        self.assertIn(
            "command timed out after 1 seconds",
            endpoint.requests[1]["messages"][-1]["content"],
        )
        self.assertEqual(process.returncode, 0)

    def test_command_timeout(self):
        result, _ = self.run_agent(
            [tool_response("sleep 3"), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            command_timeout="1",
        )
        self.assertIn("command timed out after 1 seconds", result.stdout)

    def test_timeout_flag_overrides_env(self):
        result, endpoint = self.run_agent(
            [tool_response("sleep 3"), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            command_timeout="600",
            timeout_flag="1",
        )
        self.assertIn("command timeout: 1s", result.stdout)
        self.assertIn("command timed out after 1 seconds", result.stdout)
        self.assertIn(
            "[command timed out after 1 seconds] exit status",
            endpoint.requests[1]["messages"][-1]["content"],
        )

    def test_timeout_flag_zero_disables_timeout(self):
        result, _ = self.run_agent(
            [tool_response("sleep 2; echo slept-well"), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            command_timeout="1",
            timeout_flag="0",
        )
        self.assertIn("slept-well", result.stdout)
        self.assertNotIn("command timed out", result.stdout)
        self.assertIn("command timeout: none", result.stdout)

    def test_timeout_flag_rejects_invalid_values(self):
        invalid = (["-t", "abc"], ["-t", "-1"], ["-t", "1801"], ["-t", ""], ["-t", "1", "-t", "2"])
        for args in invalid:
            with self.subTest(args=args):
                process = subprocess.run(
                    [EXECUTABLE, *args, "-e", "x"],
                    input="",
                    text=True,
                    capture_output=True,
                    env={"PATH": os.environ["PATH"]},
                )
                self.assertEqual(process.returncode, 2)

    def test_command_output_is_tail_truncated(self):
        result, endpoint = self.run_agent(
            [
                tool_response("(echo HEADMARK; seq 2 22000; echo TAILMARK)"),
                text_response("done"),
            ],
            full_access=True,
            exec_prompt="dump",
            command_timeout="30",
        )
        self.assertIn("HEADMARK", result.stdout)
        self.assertIn("TAILMARK", result.stdout)
        content = endpoint.requests[1]["messages"][-1]["content"]
        self.assertIn("bytes dropped]", content)
        self.assertIn("[output tail]", content)
        self.assertIn("TAILMARK", content)
        self.assertNotIn("HEADMARK", content)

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
        result, _ = self.run_agent(
            [],
            "go\n\n/exit\n\n",
            extra_env={
                "AI_API_URL": "http://no-such-host-zz.invalid:8090/v1/chat/completions"
            },
        )
        self.assertEqual(
            result.stdout.count("error: resolve no-such-host-zz.invalid"), 1
        )
        self.assertNotIn("[retrying", result.stdout)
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

    def test_reset_connection_reconnects_and_reports_reconnected(self):
        # A connection reset mid-request retries as a network reconnect,
        # and once a connection lands again the backend tells the TUI so:
        # [AI reconnected] is the marker its border keys the wait wording
        # back on. Run under --ui to observe the marker the plain modes
        # do not print.
        class ResetFirstRequest(Endpoint):
            def __init__(self, responses):
                super().__init__(responses)
                self.resets = 1

            def handle(self, client):
                if self.resets > 0:
                    self.resets -= 1
                    # A zero-second linger closes with RST, so the client
                    # meets ECONNRESET mid-request instead of a clean
                    # end-of-stream.
                    client.setsockopt(
                        socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0)
                    )
                    client.close()
                    return
                super().handle(client)

        endpoint = ResetFirstRequest([text_response("recovered")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        result = subprocess.run(
            [EXECUTABLE, "--ui"],
            input="go\n\n/exit\n\n",
            text=True,
            capture_output=True,
            timeout=30,
            cwd=scratch.name,
            env={
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "10",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
                "HOME": self.scratch_home(),
            },
        )
        self.assertEqual(result.returncode, 0)
        self.assertIn("[reconnecting in 1s (attempt 2/5)]", result.stdout)
        self.assertIn("[AI reconnected]", result.stdout)
        self.assertNotIn("[retrying", result.stdout)
        self.assertIn("recovered", result.stdout)
        self.assertEqual(len(endpoint.requests), 1)

    def test_context_compaction_keeps_a_user_message(self):
        # MAX_MESSAGES forces a fold while the single user prompt is still
        # the only user message; every request must keep one. Two system
        # messages plus the prompt and eleven tool rounds fill the window,
        # so the tool reply of round eleven triggers the fold.
        responses = [tool_response("true") for _ in range(11)]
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
        self.assertEqual(len(endpoint.requests), 13)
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

    def pinned_summary(self, request):
        for message in request["messages"]:
            if (
                message.get("role") == "system"
                and "CONVERSATION SUMMARY" in (message.get("content") or "")
            ):
                return message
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
        self.assertIn("[context] Dropped the oldest non-system message.", result.stdout)
        self.assertIn(", compacted ×1", result.stdout)
        followup = endpoint.requests[-1]
        self.assertIsNotNone(self.pinned_summary(followup))
        contents = [m.get("content") or "" for m in followup["messages"]]
        self.assertNotIn("turn-01", contents)
        self.assertNotIn("turn-02", contents)
        self.assertIn("turn-03", contents)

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
        self.assertIn("[AI request active]", window)
        self.assertIn("[AI request inactive]", window)
        # The fold lands between one response's stream and the reprint
        # check, so the response that triggered it must still print
        # exactly once.
        for index in range(1, 14):
            self.assertLessEqual(result.stdout.count(f"answer-{index:02d}"), 1)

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
        self.assertIn("[context] Dropped the oldest non-system message.", result.stdout)
        self.assertIn("answer-13", result.stdout)
        followup = endpoint.requests[-1]
        self.assertIsNone(self.pinned_summary(followup))
        contents = [m.get("content") or "" for m in followup["messages"]]
        self.assertNotIn("turn-01", contents)
        self.assertIn("turn-03", contents)
        self.assertNotIn(", compacted", result.stdout)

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

    def test_session_records_summary_and_continue_resumes_it(self):
        with tempfile.TemporaryDirectory() as workspace:
            self.run_agent(
                [
                    text_response("answer-01"),
                    text_response("answer-02"),
                    text_response("folded state"),
                    text_response("answer-03"),
                ],
                "turn-01\n\nturn-02\n\n/compact\n\nturn-03\n\n/exit\n\n",
                cwd=workspace,
                flags=("-S", "session"),
                timeout=30,
            )
            lines = self.read_session(workspace)
            self.assertEqual(
                [line.get("role") for line in lines],
                ["_summary", "user", "assistant", "user", "assistant"],
            )
            self.assertEqual(lines[0]["content"], "folded state")
            result, endpoint = self.run_agent(
                [text_response("fresh reply")],
                "turn-04\n\n/exit\n\n",
                cwd=workspace,
                flags=("--continue",),
            )
            self.assertIn("[session] resumed 4 messages", result.stdout)
            pinned = self.pinned_summary(endpoint.requests[0])
            self.assertIsNotNone(pinned)
            self.assertIn("folded state", pinned["content"])
            users = [
                message["content"]
                for message in endpoint.requests[0]["messages"]
                if message["role"] == "user"
            ]
            self.assertEqual(users, ["turn-02", "turn-03", "turn-04"])

    def test_task_tool_delegates_to_subagent(self):
        prompt = "Count the lines in notes.txt and report only the number."
        result, endpoint = self.run_agent(
            [
                named_tool_response("task", {"prompt": prompt}),
                text_response("notes.txt has 3 lines"),
                text_response("delegation complete"),
            ],
            full_access=True,
            exec_prompt="delegate the count",
            timeout=30,
        )
        self.assertIn("[AI delegates task]:", result.stdout)
        # The child's output streams live to the human...
        self.assertIn("notes.txt has 3 lines", result.stdout)
        # ...parent request, child request, parent follow-up.
        self.assertEqual(len(endpoint.requests), 3)
        child_users = [
            message
            for message in endpoint.requests[1]["messages"]
            if message["role"] == "user"
        ]
        self.assertIn(prompt, child_users[-1]["content"])
        # The child is a subagent: no task tool, transcripts off.
        child_tools = {
            tool["function"]["name"] for tool in endpoint.requests[1]["tools"]
        }
        self.assertNotIn("task", child_tools)
        self.assertIn("run_terminal_command", child_tools)
        # Memory is workspace-durable, so subagents see it too.
        self.assertIn("memory", child_tools)
        tool_reply = self.tool_replies(endpoint, 2)[-1]
        self.assertIn("notes.txt has 3 lines", tool_reply["content"])
        self.assertIn("exit status 0", tool_reply["content"])

    def test_task_tool_disabled_inside_subagents(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("task", {"prompt": "nested work"}),
                text_response("handled it myself"),
            ],
            exec_prompt="delegate",
            extra_env={"AI_SUBAGENT": "1"},
            timeout=30,
        )
        self.assertIn("[AI delegates task]:", result.stdout)
        tool_names = {tool["function"]["name"] for tool in endpoint.requests[0]["tools"]}
        self.assertNotIn("task", tool_names)
        tool_reply = self.tool_replies(endpoint, 1)[-1]
        self.assertIn("delegation is disabled", tool_reply["content"])
        self.assertIn("handled it myself", result.stdout)

    def test_no_shell_disables_terminal_and_job_tools(self):
        result, endpoint = self.run_agent(
            [
                tool_response("true"),
                text_response("done"),
            ],
            exec_prompt="run something",
            flags=("--no-shell",),
            timeout=30,
        )
        tool_names = {tool["function"]["name"] for tool in endpoint.requests[0]["tools"]}
        self.assertNotIn("run_terminal_command", tool_names)
        self.assertNotIn("start_job", tool_names)
        self.assertNotIn("stop_job", tool_names)
        self.assertIn("read_file", tool_names)
        self.assertIn("apply_patch", tool_names)
        self.assertIn("task_state", tool_names)
        tool_reply = self.tool_replies(endpoint, 1)[-1]
        self.assertIn("disabled by --no-shell", tool_reply["content"])
        self.assertIn("done", result.stdout)

    def test_task_output_tail_is_bounded(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("task", {"prompt": "print a numbered dump"}),
                tool_response("(echo HEADMARK; seq 2 30000; echo TAILMARK)"),
                text_response("dumped"),
                text_response("wrapped up"),
            ],
            full_access=True,
            exec_prompt="delegate the dump",
            timeout=60,
        )
        self.assertEqual(len(endpoint.requests), 4)
        tool_reply = self.tool_replies(endpoint, 3)[-1]
        self.assertIn("exit status 0", tool_reply["content"])
        self.assertIn("bytes dropped]", tool_reply["content"])
        self.assertIn("TAILMARK", tool_reply["content"])
        self.assertNotIn("HEADMARK", tool_reply["content"])

    def test_parallel_task_calls_run_concurrently(self):
        result, endpoint = self.run_agent(
            [
                multi_task_response(
                    [("call-a", "mark fanout-a"), ("call-b", "mark fanout-b")]
                ),
                tool_response(
                    "touch fanout-a; for i in $(seq 40); do "
                    "[ -f fanout-b ] && break; sleep 0.05; done; [ -f fanout-b ]"
                ),
                tool_response(
                    "touch fanout-b; for i in $(seq 40); do "
                    "[ -f fanout-a ] && break; sleep 0.05; done; [ -f fanout-a ]"
                ),
                text_response("marker set"),
                text_response("marker set"),
                text_response("both markers set"),
            ],
            full_access=True,
            exec_prompt="mark both",
            command_timeout="4",
            timeout=60,
        )
        self.assertEqual(len(endpoint.requests), 6)
        replies = self.tool_replies(endpoint, len(endpoint.requests) - 1)
        self.assertEqual({reply["tool_call_id"] for reply in replies}, {"call-a", "call-b"})
        for reply in replies:
            self.assertIn("exit status 0", reply["content"])
            self.assertNotIn("timed out", reply["content"])
        self.assertIn("both markers set", result.stdout)

    def test_more_task_calls_than_slots_all_complete(self):
        pairs = [("call-%d" % index, "subtask %d" % index) for index in range(1, 7)]
        result, endpoint = self.run_agent(
            [multi_task_response(pairs)]
            + [text_response("ok") for _ in pairs]
            + [text_response("all six done")],
            full_access=True,
            exec_prompt="fan out",
            timeout=60,
        )
        self.assertEqual(len(endpoint.requests), 8)
        replies = self.tool_replies(endpoint, len(endpoint.requests) - 1)
        self.assertEqual(
            {reply["tool_call_id"] for reply in replies},
            {call_id for call_id, _ in pairs},
        )
        for reply in replies:
            self.assertIn("ok", reply["content"])
        self.assertIn("all six done", result.stdout)

    def test_parallel_task_deadline_marks_each_slot(self):
        result, endpoint = self.run_agent(
            [
                multi_task_response(
                    [("call-a", "sleep a while"), ("call-b", "sleep a while too")]
                ),
                tool_response("sleep 5"),
                tool_response("sleep 5"),
                text_response("slept"),
                text_response("slept"),
                text_response("both timed out"),
            ],
            full_access=True,
            exec_prompt="sleep in parallel",
            command_timeout="1",
            timeout=60,
        )
        replies = self.tool_replies(endpoint, len(endpoint.requests) - 1)
        self.assertEqual({reply["tool_call_id"] for reply in replies}, {"call-a", "call-b"})
        for reply in replies:
            self.assertIn("timed out after 1 seconds", reply["content"])
        # The first slot of a batch keeps the untagged header; later slots
        # are numbered, so both console timeout lines must appear.
        self.assertIn("[task timed out after 1 seconds]", result.stdout)
        self.assertIn("[task 2 timed out after 1 seconds]", result.stdout)

    def test_subagent_leaves_no_transcript(self):
        with tempfile.TemporaryDirectory() as workspace:
            self.run_agent(
                [
                    named_tool_response("task", {"prompt": "inspect the workspace"}),
                    text_response("all quiet"),
                    text_response("done"),
                ],
                full_access=True,
                exec_prompt="delegate",
                cwd=workspace,
                flags=("-S", "session"),
                timeout=30,
            )
            lines = self.read_session(workspace)
        roles = [line.get("role") for line in lines]
        self.assertIn("user", roles)
        self.assertIn("assistant", roles)
        # The child never wrote its own conversation to the shared session.
        child_records = [
            line
            for line in lines
            if line.get("role") == "assistant" and line.get("content") == "all quiet"
        ]
        self.assertEqual(child_records, [])

    def test_task_call_writes_child_transcript(self):
        with tempfile.TemporaryDirectory() as workspace:
            result, endpoint = self.run_agent(
                [
                    named_tool_response("task", {"prompt": "inspect the tree"}),
                    tool_response("echo child-ran"),
                    text_response("child summary"),
                    text_response("parent wrapped up"),
                ],
                full_access=True,
                exec_prompt="delegate the inspection",
                cwd=workspace,
                flags=("-S", "work"),
                timeout=60,
            )
            self.assertEqual(len(endpoint.requests), 4)
            self.assertIn("parent wrapped up", result.stdout)
            transcript = os.path.join(workspace, ".ai", "tasks", "work.t0.jsonl")
            self.assertTrue(os.path.isfile(transcript), "child transcript missing")
            with open(transcript, encoding="utf-8") as handle:
                child_body = handle.read()
            self.assertIn("child summary", child_body)
            # The parent session keeps the tool result, pointing at the file.
            parent = os.path.join(self.session_store(workspace), "work.jsonl")
            self.assertTrue(os.path.isfile(parent))
            with open(parent, encoding="utf-8") as handle:
                parent_body = handle.read()
            self.assertIn("exit status 0", parent_body)
            self.assertIn(".ai/tasks/work.t0.jsonl", parent_body)
            self.assertIn("parent wrapped up", parent_body)

    def test_second_task_call_writes_next_transcript(self):
        with tempfile.TemporaryDirectory() as workspace:
            result, endpoint = self.run_agent(
                [
                    named_tool_response("task", {"prompt": "first look"}),
                    tool_response("echo first-child"),
                    text_response("first child done"),
                    named_tool_response("task", {"prompt": "second look"}),
                    tool_response("echo second-child"),
                    text_response("second child done"),
                    text_response("both delegated"),
                ],
                full_access=True,
                exec_prompt="delegate twice",
                cwd=workspace,
                flags=("-S", "work"),
                timeout=60,
            )
            self.assertEqual(len(endpoint.requests), 7)
            self.assertIn("both delegated", result.stdout)
            tasks_dir = os.path.join(workspace, ".ai", "tasks")
            entries = sorted(os.listdir(tasks_dir))
            self.assertEqual(entries, ["work.t0.jsonl", "work.t1.jsonl"])
            for name, marker in (
                ("work.t0.jsonl", "first child done"),
                ("work.t1.jsonl", "second child done"),
            ):
                with open(os.path.join(tasks_dir, name), encoding="utf-8") as handle:
                    self.assertIn(marker, handle.read())

    def test_task_call_without_session_writes_no_transcript(self):
        with tempfile.TemporaryDirectory() as workspace:
            result, endpoint = self.run_agent(
                [
                    named_tool_response("task", {"prompt": "peek around"}),
                    tool_response("echo solo-child"),
                    text_response("solo done"),
                    text_response("parent done"),
                ],
                full_access=True,
                exec_prompt="delegate without a session",
                cwd=workspace,
                timeout=60,
            )
            self.assertEqual(len(endpoint.requests), 4)
            self.assertIn("parent done", result.stdout)
            self.assertFalse(os.path.exists(os.path.join(workspace, ".ai")))

    def test_continue_after_delegation_resumes_parent_not_child(self):
        with tempfile.TemporaryDirectory() as workspace:
            self.run_agent(
                [
                    named_tool_response("task", {"prompt": "inspect the tree"}),
                    tool_response("echo child-ran"),
                    text_response("child summary"),
                    text_response("parent wrapped up"),
                ],
                full_access=True,
                exec_prompt="delegate the inspection",
                cwd=workspace,
                flags=("-S", "work"),
                timeout=60,
            )
            result, endpoint = self.run_agent(
                [text_response("resumed answer")],
                "follow up\n\n/exit\n\n",
                cwd=workspace,
                flags=("--continue",),
                timeout=60,
            )
            self.assertIn("[session] resumed", result.stdout)
            self.assertIn("work.jsonl", result.stdout)
            self.assertNotIn("work.t0.jsonl", result.stdout)
            self.assertIn("resumed answer", result.stdout)
            # The replayed conversation is the parent's: it carries the
            # delegation tool result, not the child's private turns.
            self.assertIn(
                ".ai/tasks/work.t0.jsonl", json.dumps(endpoint.requests[0])
            )

    def test_tui_model_and_attachment_are_forwarded(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI option forwarding")
        with tempfile.TemporaryDirectory() as workspace:
            source = os.path.join(workspace, "source.txt")
            with open(source, "w", encoding="utf-8") as handle:
                handle.write("attached <value>")
            endpoint = Endpoint([text_response("done")])
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-options-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = os.environ.copy()
            environment["AI_API_URL"] = f"http://127.0.0.1:{endpoint.port}/v1"
            environment["AI_TIMEOUT_SECONDS"] = "2"
            environment["AI_COMMAND_TIMEOUT_SECONDS"] = "2"
            environment["AI_MODEL"] = "environment-model"
            subprocess.run(
                [
                    "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "120", "-y", "30",
                    "-n", server, TUI_EXECUTABLE, "tui", "-C", workspace,
                    "-f", "source.txt", "-m", "tui-model",
                ],
                env=environment,
                check=True,
                timeout=5,
            )
            self.addCleanup(
                quiet_tmux_kill_session, server
            )
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "explain"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                if endpoint.requests:
                    break
                time.sleep(0.1)
            self.assertTrue(endpoint.requests, "TUI did not reach the endpoint")
            request = endpoint.requests[0]
            self.assertEqual(request["model"], "tui-model")
            content = request["messages"][-1]["content"]
            self.assertIn('<file path="source.txt">\nattached &lt;value&gt;\n</file>', content)
            self.assertTrue(content.endswith("explain"))
            # C-Q is the one-press exit; F1 needs a pair now.
            subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)

    def test_tui_workspace_scope_is_forwarded(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI workspace forwarding")
        with tempfile.TemporaryDirectory() as workspace:
            endpoint = Endpoint([tool_response("pwd"), text_response("done")])
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-workspace-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = os.environ.copy()
            environment.update(
                {
                    "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                    "AI_TIMEOUT_SECONDS": "2",
                    "AI_COMMAND_TIMEOUT_SECONDS": "2",
                    "PATH": os.environ["PATH"],
                }
            )
            subprocess.run(
                [
                    "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                    "-n", server, TUI_EXECUTABLE, "tui", "-C", workspace,
                    "--full-access",
                ],
                env=environment,
                check=True,
                timeout=5,
            )
            self.addCleanup(
                quiet_tmux_kill_session, server
            )
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "where"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            time.sleep(0.5)
            deadline = time.monotonic() + 5
            found = False
            while time.monotonic() < deadline:
                output = subprocess.run(
                    ["tmux", "capture-pane", "-p", "-t", server],
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=5,
                ).stdout
                if workspace in output:
                    found = True
                    break
                time.sleep(0.2)
            self.assertTrue(found, f"workspace path not shown in TUI:\n{output}")

    def test_tui_timeout_flag_is_forwarded(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI timeout forwarding")
        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-timeout-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "600",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui", "-t", "17",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(
            quiet_tmux_kill_session, server
        )
        found = False
        output = ""
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            output = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout
            if "command timeout: 17s" in output:
                found = True
                break
            time.sleep(0.2)
        self.assertTrue(found, f"timeout banner not shown in TUI:\n{output}")

    def test_tui_exec_path_overflow_refused_cleanly(self):
        # /proc/self/exe reports the path of the running file, so a
        # binary whose path is 4095 bytes long is the shallowest one
        # that fills the 4096-byte executable_path buffer. The boundary
        # matrix runs in test/test_execpath.c against synthetic link
        # targets; this is the end-to-end check on the real binary.
        with tempfile.TemporaryDirectory() as scratch:

            def deep_copy(exec_len):
                deep = os.path.join(scratch, "L%d" % exec_len, "deep")
                os.makedirs(deep)
                budget = exec_len - len("/tui")
                while len(deep) + 1 + 200 <= budget:
                    deep = os.path.join(deep, "d" * 200)
                    os.makedirs(deep)
                rest = budget - len(deep) - 1
                if rest > 0:
                    deep = os.path.join(deep, "d" * rest)
                    os.makedirs(deep)
                self.assertEqual(len(deep), budget)
                tui = os.path.join(deep, "tui")
                shutil.copy2(TUI_EXECUTABLE, tui)
                os.chmod(tui, 0o755)
                return tui

            environment = {
                "PATH": "/usr/bin:/bin",
                "AI_API_URL": "http://127.0.0.1:1",
            }
            # One byte short of the boundary the resolver still
            # succeeds and the run dies later in ncurses, so the
            # refusal message must not appear: the message tracks the
            # path length, not the missing terminal.
            completed = subprocess.run(
                [deep_copy(4094), "tui"],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=10,
                env=environment,
            )
            self.assertNotIn(
                "unable to locate the ai executable", completed.stderr
            )
            # At the boundary the resolver refuses before ncurses ever
            # starts.
            completed = subprocess.run(
                [deep_copy(4095), "tui"],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=10,
                env=environment,
            )
            self.assertEqual(completed.returncode, 1)
            self.assertIn(
                "unable to locate the ai executable", completed.stderr
            )

    def test_tui_think_flag_is_forwarded(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI --think forwarding")
        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-think-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "600",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "120", "-y", "30",
                "-n", server, TUI_EXECUTABLE, "tui", "--think", "high",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        found = False
        output = ""
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            output = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout
            if "thinking: high" in output:
                found = True
                break
            time.sleep(0.2)
        self.assertTrue(found, f"thinking banner not shown in TUI:\n{output}")

    def test_tui_load_flag_is_forwarded(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI --load forwarding")
        with tempfile.TemporaryDirectory() as workspace:
            init = os.path.join(workspace, "init.l")
            with open(init, "w", encoding="utf-8") as handle:
                handle.write('(ai-send "startup context: from init.l")\n')
                handle.write(
                    '(defun greet () (ai-print "greet-ran"))\n'
                    '(ai-define-command "greet" "banner-counted command" #\'greet)\n'
                )
            endpoint = Endpoint([text_response("done")])
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-load-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = os.environ.copy()
            environment.update(
                {
                    "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                    "AI_TIMEOUT_SECONDS": "2",
                    "AI_COMMAND_TIMEOUT_SECONDS": "2",
                    "PATH": os.environ["PATH"],
                }
            )
            subprocess.run(
                [
                    "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "120", "-y", "30",
                    "-n", server, TUI_EXECUTABLE, "tui", "-C", workspace,
                    "--load", "init.l",
                ],
                env=environment,
                check=True,
                timeout=5,
            )
            self.addCleanup(
                quiet_tmux_kill_session, server
            )
            time.sleep(0.5)
            # The backend banner tail lands in the thoughts pane and names
            # the loaded Lisp surface, so the flag is visible at a glance.
            banner = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout
            self.assertIn(
                "Lisp plugins: 1 command(s) loaded; /plugins lists them.", banner
            )
            subprocess.run(["tmux", "send-keys", "-t", server, "explain"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                if endpoint.requests:
                    break
                time.sleep(0.1)
            self.assertTrue(endpoint.requests, "TUI did not reach the endpoint")
            messages = endpoint.requests[0]["messages"]
            injected = messages[-2]
            self.assertEqual(injected["role"], "user")
            self.assertIn("startup context: from init.l", injected["content"])
            self.assertTrue(messages[-1]["content"].endswith("explain"))
            # C-Q is the one-press exit; F1 needs a pair now.
            subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)

    def launch_tui(self, server, args=()):
        # Shared TUI-in-tmux scaffold: one unused response keeps the
        # endpoint up; every Ctrl+C test drives keys through the pane.
        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        # -s names the session (the other TUI tests use -n, a window name,
        # which has-session cannot match); liveness checks need the session.
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-s", server, TUI_EXECUTABLE, "tui", *args,
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)

        def pane_text():
            return subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout

        def session_alive():
            return (
                subprocess.run(
                    ["tmux", "has-session", "-t", server],
                    capture_output=True,
                    timeout=5,
                ).returncode
                == 0
            )

        # The banner's last line is the sync point for "the TUI is up and
        # the agent's output is flowing"; it stays visible at 24 rows.
        deadline = time.monotonic() + 5
        output = ""
        while time.monotonic() < deadline:
            output = pane_text()
            if "Every command is shown" in output:
                break
            time.sleep(0.2)
        self.assertIn("Every command is shown", output)
        return pane_text, session_alive

    def test_tui_double_ctrl_c_quits(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the double Ctrl+C quit")
        server = f"ai-tui-ctrl-c-quit-{os.getpid()}"
        _, session_alive = self.launch_tui(server)
        # Back-to-back presses stay well inside the two-second window;
        # buffered input keeps them from racing the interface.
        subprocess.run(["tmux", "send-keys", "-t", server, "C-c"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "C-c"], check=True)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and session_alive():
            time.sleep(0.2)
        self.assertFalse(session_alive(), "double Ctrl+C did not quit the TUI")

    def test_tui_ctrl_c_pair_expires(self):
        # Seconds apart, the presses are two firsts: the hint returns with
        # the second press and the session lives until C-Q.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the Ctrl+C pair expiry")
        server = f"ai-tui-ctrl-c-expire-{os.getpid()}"
        pane_text, session_alive = self.launch_tui(server)
        subprocess.run(["tmux", "send-keys", "-t", server, "C-c"], check=True)
        deadline = time.monotonic() + 5
        output = ""
        while time.monotonic() < deadline:
            output = pane_text()
            if "F1/C-C again" in output:
                break
            time.sleep(0.2)
        self.assertIn("F1/C-C again", output)
        # Three seconds exceeds the window at time() granularity; the
        # title returns to its key hints on its own, with no key pressed.
        # "RET submit" names the title; the banner says "Enter submit".
        time.sleep(3)
        deadline = time.monotonic() + 5
        restored = ""
        while time.monotonic() < deadline:
            restored = pane_text()
            if "F1/C-C again" not in restored and "RET submit" in restored:
                break
            time.sleep(0.2)
        self.assertNotIn("F1/C-C again", restored, f"hint did not expire:\n{restored}")
        self.assertIn("RET submit", restored, f"key hints not restored:\n{restored}")
        # The next press is a fresh first: it hints again instead of
        # quitting, and the session lives until C-Q.
        subprocess.run(["tmux", "send-keys", "-t", server, "C-c"], check=True)
        deadline = time.monotonic() + 5
        again = ""
        while time.monotonic() < deadline:
            again = pane_text()
            if "F1/C-C again" in again:
                break
            time.sleep(0.2)
        self.assertIn("F1/C-C again", again, f"second press did not hint again:\n{again}")
        self.assertTrue(session_alive(), "an expired Ctrl+C pair quit the TUI")
        # C-Q ends the session in one press, with or without a pair pending.
        subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and session_alive():
            time.sleep(0.2)
        self.assertFalse(session_alive(), "C-Q did not quit the TUI")

    def test_tui_f1_mis_hit_needs_a_pair(self):
        # F1 sits beside F2/F3 on the keyboard, so one stray press must
        # cost a hint, not the session; the second press quits.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the F1 pair quit")
        server = f"ai-tui-f1-pair-{os.getpid()}"
        pane_text, session_alive = self.launch_tui(server)
        subprocess.run(["tmux", "send-keys", "-t", server, "F1"], check=True)
        deadline = time.monotonic() + 5
        output = ""
        while time.monotonic() < deadline:
            output = pane_text()
            if "F1/C-C again" in output:
                break
            time.sleep(0.2)
        self.assertIn("F1/C-C again", output, f"single F1 did not arm the hint:\n{output}")
        self.assertTrue(session_alive(), "a single F1 quit the TUI")
        # The hint also names C-C: a Ctrl+C completing an F1's pair quits
        # just the same, so the pair crosses quit keys.
        subprocess.run(["tmux", "send-keys", "-t", server, "C-c"], check=True)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and session_alive():
            time.sleep(0.2)
        self.assertFalse(session_alive(), "the second press of the pair did not quit the TUI")

    def test_tui_f2_carries_status_while_maximized(self):
        # F2 hides the commands pane, and with it the border that showed the
        # working wait; the maximized thoughts border carries the same fact
        # so the heartbeat survives the maximize, and comes back on restore.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the F2 status carry")
        server = f"ai-tui-f2-status-{os.getpid()}"
        endpoint = Endpoint([text_response("done")], delay=12)
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "20",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-s", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)

        def pane_text():
            return subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True, capture_output=True, text=True, timeout=5,
            ).stdout

        deadline = time.monotonic() + 5
        output = ""
        while time.monotonic() < deadline:
            output = pane_text()
            if "Every command is shown" in output:
                break
            time.sleep(0.2)
        self.assertIn("Every command is shown", output)
        subprocess.run(["tmux", "send-keys", "-t", server, "hello"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 5
        working = ""
        while time.monotonic() < deadline:
            working = pane_text()
            if "AI is working" in working:
                break
            time.sleep(0.2)
        self.assertIn("AI is working", working, f"working status missing before F2:\n{working}")
        # F2 maximizes the thoughts pane: the commands pane and its border
        # disappear, and the working status reappears on the thoughts one.
        subprocess.run(["tmux", "send-keys", "-t", server, "F2"], check=True)
        deadline = time.monotonic() + 5
        maximized = ""
        while time.monotonic() < deadline:
            maximized = pane_text()
            if "AI Command Status" not in maximized:
                break
            time.sleep(0.2)
        self.assertNotIn(
            "AI Command Status", maximized, f"thoughts pane not maximized:\n{maximized}"
        )
        self.assertIn(
            "AI is working", maximized, f"working status lost on maximize:\n{maximized}"
        )
        # A second F2 restores the equal split and the commands border.
        subprocess.run(["tmux", "send-keys", "-t", server, "F2"], check=True)
        deadline = time.monotonic() + 5
        restored = ""
        while time.monotonic() < deadline:
            restored = pane_text()
            if "AI Command Status" in restored:
                break
            time.sleep(0.2)
        self.assertIn("AI Command Status", restored)
        self.assertIn(
            "AI is working", restored, f"working status lost on restore:\n{restored}"
        )
        # C-Q is the one-press exit; F1 needs a pair now.
        subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)

    def test_tui_prompt_cue_marks_end_of_response(self):
        # tty mode ends every response with a [You] prompt; the TUI shows
        # the same cue as the last thoughts row, so the end of a response
        # is visible without waiting for the next submit. The startup
        # prompt gets no cue row (the banner's model line stays visible);
        # the first echo carries its own marker and the cue closes the
        # response. On later turns the echo under a pending cue adds only
        # its text, so markers never double up.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the prompt cue")
        server = f"ai-tui-prompt-cue-{os.getpid()}"
        endpoint = Endpoint([text_response("done answer"), text_response("second reply")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "5",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-s", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)

        def pane_text():
            return subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True, capture_output=True, text=True, timeout=5,
            ).stdout

        deadline = time.monotonic() + 5
        startup = ""
        while time.monotonic() < deadline:
            startup = pane_text()
            if "Every command is shown" in startup and "command timeout" in startup:
                break
            time.sleep(0.2)
        self.assertIn(
            "command timeout", startup, f"startup banner pushed out of the pane:\n{startup}"
        )
        self.assertEqual(
            startup.count("[You]:"), 0, f"startup prompt must not get a cue row:\n{startup}"
        )
        subprocess.run(["tmux", "send-keys", "-t", server, "hello"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 8
        exchanged = ""
        while time.monotonic() < deadline:
            exchanged = pane_text()
            if "done answer" in exchanged and exchanged.count("[You]:") == 2:
                break
            time.sleep(0.2)
        self.assertIn("done answer", exchanged, f"response missing:\n{exchanged}")
        self.assertEqual(
            exchanged.count("[You]:"),
            2,
            f"expected the echo marker plus the end-of-response cue, no more:\n{exchanged}",
        )
        self.assertIn("hello", exchanged)
        # The end-of-response cue sits below the response it closes.
        self.assertLess(
            exchanged.index("done answer"),
            exchanged.rindex("[You]:"),
            f"cue not after the response:\n{exchanged}",
        )
        # A second turn: the pending cue row is the marker for this submit's
        # echo, which adds only its text — never a stacked duplicate marker.
        # The first exchange's marker may have scrolled off the pane's top,
        # so assert on row structure, not on the visible count.
        subprocess.run(["tmux", "send-keys", "-t", server, "again"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 8
        reexchanged = ""
        while time.monotonic() < deadline:
            reexchanged = pane_text()
            if (
                "second reply" in reexchanged
                and reexchanged.rindex("[You]:") > reexchanged.index("second reply")
            ):
                break
            time.sleep(0.2)
        self.assertIn("second reply", reexchanged, f"second response missing:\n{reexchanged}")
        # Each pane row runs between the left and right border bars.
        rows = [
            line[1:].strip().rstrip("│").strip()
            for line in reexchanged.splitlines()
            if line.startswith("│")
        ]
        again_row = next((i for i, row in enumerate(rows) if row == "again"), -1)
        self.assertGreater(again_row, 0, f"second echo row missing:\n{reexchanged}")
        self.assertEqual(rows[again_row - 1], "[You]:", f"echo not under the cue:\n{reexchanged}")
        for i in range(1, len(rows)):
            self.assertFalse(
                rows[i] == "[You]:" and rows[i - 1] == "[You]:",
                f"stacked [You]: rows mean a duplicate marker:\n{reexchanged}",
            )
        # C-Q is the one-press exit; F1 needs a pair now.
        subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)

    def test_tui_quiet_toggles_command_output_folding(self):
        # /quiet means the same thing in the TUI as in the plain terminal:
        # the backend folds command output, and the reply lands in the
        # thoughts pane like the force-mode notices.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the TUI /quiet reply")
        server = f"ai-tui-quiet-{os.getpid()}"
        pane_text, _ = self.launch_tui(server)
        subprocess.run(["tmux", "send-keys", "-t", server, "/quiet"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 5
        output = ""
        while time.monotonic() < deadline:
            output = pane_text()
            if "quiet mode is now ON" in output:
                break
            time.sleep(0.2)
        self.assertIn("quiet mode is now ON", output, f"TUI /quiet reply missing:\n{output}")
        self.assertNotIn("plain-terminal feature", output, "the TUI still declines /quiet")

    def test_tui_quiet_flag_starts_folded(self):
        # ai tui --quiet forwards to the backend: the banner line is the
        # visible proof the fold is on before the first command runs.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the TUI --quiet flag")
        server = f"ai-tui-quiet-flag-{os.getpid()}"
        pane_text, _ = self.launch_tui(server, args=["--quiet"])
        deadline = time.monotonic() + 5
        output = ""
        while time.monotonic() < deadline:
            output = pane_text()
            if "Command output folds on screen" in output:
                break
            time.sleep(0.2)
        self.assertIn("Command output folds on screen", output, f"TUI --quiet banner missing:\n{output}")

    def test_tui_quiet_folds_command_output_in_command_pane(self):
        # The point of --quiet in the TUI: the command pane keeps the
        # command line and the fold marker with the exit status, and the
        # output bytes themselves never reach the screen.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the TUI quiet fold")
        endpoint = Endpoint([tool_response("seq 1 200"), text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-quiet-fold-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui", "--quiet",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.5)
        subprocess.run(["tmux", "send-keys", "-t", server, "run command"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 5
        output = ""
        while time.monotonic() < deadline:
            output = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout
            if "Decision (RET submit)" in output:
                break
            time.sleep(0.2)
        subprocess.run(["tmux", "send-keys", "-t", server, "a"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            output = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout
            if "[output folded: 692 bytes" in output:
                break
            time.sleep(0.2)
        self.assertIn("[AI requests command]: seq 1 200", output, f"command line missing:\n{output}")
        self.assertIn("[output folded: 692 bytes, exit status 0", output, f"fold marker missing:\n{output}")
        self.assertNotIn("\n7\n8\n9\n", output, "command output reached the TUI screen")
        self.assertNotIn("199\n200", output, "the fold peeked at the output tail")

    def test_tui_wrapped_command_colors_marker_only(self):
        # A long command wraps onto a second pane row; the [AI requests
        # command] label keeps its color while the payload after it — and
        # the row it wraps onto — stay plain, so command text reads as
        # data rather than extending the marker highlight across the wrap.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI command rendering")
        endpoint = Endpoint([tool_response("echo " + "a" * 90), text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-wrap-color-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        # 62 columns: the pane holds 60, so "[AI requests command]: echo "
        # plus 90 a's wraps onto a second row.
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "62", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.5)
        subprocess.run(["tmux", "send-keys", "-t", server, "run it"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 5
        output = ""
        while time.monotonic() < deadline:
            output = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True, capture_output=True, text=True, timeout=5,
            ).stdout
            if "[AI requests command]" in output:
                break
            time.sleep(0.2)
        self.assertIn("[AI requests command]: echo ", output, f"command line missing:\n{output}")
        # capture-pane -e keeps the SGR escapes: the marker label carries
        # the bold-cyan pair and resets before the payload, and the
        # wrapped continuation row carries no marker color.
        raw = subprocess.run(
            ["tmux", "capture-pane", "-p", "-e", "-t", server],
            check=True, capture_output=True, text=True, timeout=5,
        ).stdout
        rows = raw.split("\n")
        marker = next((row for row in rows if "[AI requests command]" in row), None)
        self.assertIsNotNone(marker, f"command row missing from escape capture:\n{raw}")
        index = rows.index(marker)
        self.assertIn("\x1b[36m", marker, f"marker label lost its color:\n{marker}")
        self.assertIn("\x1b[0m", marker, f"payload after the label never resets to plain:\n{marker}")
        continuation = rows[index + 1]
        self.assertTrue(continuation.strip("a "), "expected the wrapped command tail")
        self.assertNotIn("\x1b[36m", continuation, f"wrapped continuation should stay plain:\n{continuation}")

    def test_tui_capped_pane_keeps_wrapped_rows_and_prompt_clean(self):
        # While the commands pane holds MAX_PANE_LINES lines, two failure
        # modes surface together. A wrapped command whose first segment fills
        # a pad row exactly would wrap the cursor past the pad's bottom-right
        # corner and implicitly scroll the pad, leaving a blank row between
        # the wrapped segments. And a read boundary that lands inside the
        # decision prompt paints its fragment into the commands pane, where
        # the cap bookkeeping made the erase a no-op and "[a]llow, [e]dit,"
        # stayed as the last pane row. Round 1 (seq 1 2600) pushes the pane
        # past its cap; round 2 streams 2734 bytes of text plus the wrapped
        # command. Both replies are held 2.5 seconds before they are sent, so
        # the pipe is empty when each lands and the 1024-byte read boundaries
        # that follow stay pinned to the reply's first byte. With 2734 text
        # bytes the third boundary lands 36 bytes into the approval prompt:
        # the pre-fix TUI painted that fragment into the commands pane, whose
        # output mode the completed command line had just claimed. The prompt
        # stays unanswered: that live state is where both defects were
        # visible.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI pane cap rendering")
        command = (
            'cd tools/ai/agent && rg -n "run_task|AI_SUBAGENT|session_subagent'
            '|session_target|parse_resume_flag|session_name|session_path|session_store" '
            "run.c session.c session.h tasks.c tasks.h cli.c main.c tool.c | head -120"
        )
        endpoint = Endpoint(
            [
                tool_response("seq 1 2600"),
                sse_response(
                    deltas=["x" * 2734],
                    tool_call_deltas=[
                        {
                            "index": 0,
                            "id": "call-2",
                            "type": "function",
                            "function": {
                                "name": "run_terminal_command",
                                "arguments": json.dumps({"command": command}),
                            },
                        }
                    ],
                ),
            ],
            delay=2.5,
        )
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-cap-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "10",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        # 130 columns: the pane holds 128, so the wrapped command's first
        # segment fills its pad row exactly. The session runs from a
        # fixed-length scratch directory so the banner stays byte-stable run
        # to run.
        workspace = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, workspace, ignore_errors=True)
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "130", "-y", "40",
                "-s", server, "-c", workspace, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.5)
        subprocess.run(["tmux", "send-keys", "-t", server, "go"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            output = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True, capture_output=True, text=True, timeout=5,
            ).stdout
            if "seq 1 2600" in output:
                break
            time.sleep(0.2)
        subprocess.run(["tmux", "send-keys", "-t", server, "a"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        # Poll for round 2 specifically: "head -120" only appears in the
        # round-2 command, so round 1's completion must not end the wait.
        # The seq output drains at the TUI read cadence during the second
        # hold, so the burst lands on an empty pipe.
        deadline = time.monotonic() + 20
        output = ""
        while time.monotonic() < deadline:
            output = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True, capture_output=True, text=True, timeout=5,
            ).stdout
            if "head -120" in output:
                break
            time.sleep(0.3)
        time.sleep(0.5)
        output = subprocess.run(
            ["tmux", "capture-pane", "-p", "-t", server],
            check=True, capture_output=True, text=True, timeout=5,
        ).stdout
        self.assertIn("head -120", output, f"round-2 command line missing:\n{output}")
        rows = output.split("\n")
        index = max(
            (i for i, row in enumerate(rows) if "[AI requests command]" in row),
            default=-1,
        )
        self.assertGreaterEqual(index, 0, f"command row missing:\n{output}")
        continuation = rows[index + 1] if index + 1 < len(rows) else ""
        self.assertTrue(
            continuation.strip().strip("│").strip(),
            f"blank row between wrapped command segments:\n{output}",
        )
        command_pane = next(
            (i for i, row in enumerate(rows) if "AI Command Status" in row), -1
        )
        decision_pane = next(
            (i for i, row in enumerate(rows) if "Decision (" in row), len(rows)
        )
        self.assertGreaterEqual(command_pane, 0, f"commands pane missing:\n{output}")
        pane_rows = "\n".join(rows[command_pane + 1 : decision_pane])
        self.assertNotIn(
            "[a]llow",
            pane_rows,
            f"raw decision prompt leaked into the commands pane:\n{output}",
        )

    def test_tui_task_state_updates_replace_previous_block(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI task-state rendering")

        first = {"replace": [{"id": 1, "title": "echo alpha"}, {"id": 2, "title": "echo beta"}]}
        second = {
            "replace": [
                {"id": 1, "title": "echo alpha", "status": "done"},
                {"id": 2, "title": "echo beta"},
            ]
        }
        endpoint = Endpoint(
            [task_state_response(first), task_state_response(second), text_response("done")]
        )
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-tasks-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "3",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.5)
        subprocess.run(["tmux", "send-keys", "-t", server, "run it"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        # Poll for the final response instead of a fixed sleep: the two task
        # state updates must both land before the single-block assertions read.
        deadline = time.monotonic() + 10
        output = ""
        while time.monotonic() < deadline:
            output = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout
            if "Next actionable: 2 (2 tasks: 1 done, 0 failed, 0 blocked)" in output:
                break
            time.sleep(0.2)
        thoughts = output.split("AI Command Status")[0]
        self.assertEqual(thoughts.count("[Task state updated]:"), 1)
        self.assertIn("1. done        echo alpha", thoughts)  # the latest state is shown
        self.assertIn("Next actionable: 2 (2 tasks: 1 done, 0 failed, 0 blocked)", thoughts)

    def test_tui_task_state_cleared_removes_block(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI task-state rendering")

        tasks = {"replace": [{"id": 1, "title": "echo alpha"}]}
        endpoint = Endpoint(
            [task_state_response(tasks), task_state_response({"replace": []}), text_response("done")]
        )
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-tasks-clear-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "3",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.5)
        subprocess.run(["tmux", "send-keys", "-t", server, "run it"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        time.sleep(4)
        output = subprocess.run(
            ["tmux", "capture-pane", "-p", "-t", server],
            check=True,
            capture_output=True,
            text=True,
            timeout=5,
        ).stdout
        thoughts = output.split("AI Command Status")[0]
        self.assertIn("[Task state cleared]", thoughts)
        self.assertNotIn("[Task state updated]:", thoughts)
        self.assertNotIn("echo alpha", thoughts)

    def test_tui_task_state_wrapped_tail_is_erased_on_replace(self):
        # A long task-state summary wraps onto extra pad rows; when the
        # next state replaces the block those rows must go with it. A
        # live session kept the wrapped tail of the old summary ("led,
        # 5 blocked)" - the back half of "failed, 5 blocked)") on the
        # row below the new one, so the pane showed counts from a state
        # that no longer existed.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI task-state rendering")

        first = {
            "replace": [
                {"id": 1, "title": "hold alpha", "depends": [7]},
                {"id": 2, "title": "hold beta", "depends": [1]},
                {"id": 3, "title": "hold gamma", "depends": [1]},
                {"id": 4, "title": "hold delta", "depends": [1]},
                {"id": 5, "title": "hold epsilon", "depends": [1]},
                {"id": 6, "title": "hold zeta", "depends": [1]},
                {"id": 7, "title": "finished", "status": "failed"},
            ]
        }
        second = {
            "replace": [
                {"id": 1, "title": "echo alpha", "status": "done"},
                {"id": 2, "title": "echo beta"},
            ]
        }
        endpoint = Endpoint(
            [task_state_response(first), task_state_response(second), text_response("done")]
        )
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-tasks-wrap-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "3",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
            }
        )
        # 62 columns: the pane holds 60, so the first summary ("Next
        # actionable: none - every open task is blocked (7 tasks: 0 done,
        # 1 failed, 6 blocked)", 90 columns) wraps to two rows while the
        # second (57 columns) fits on one. Task 1 depends on a failed
        # task, so it counts as blocked alongside the five waiting on it.
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "62", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.5)
        subprocess.run(["tmux", "send-keys", "-t", server, "run it"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 10
        output = ""
        while time.monotonic() < deadline:
            output = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout
            if "Next actionable: 2 (2 tasks: 1 done, 0 failed, 0 blocked)" in output:
                break
            time.sleep(0.2)
        thoughts = output.split("AI Command Status")[0]
        self.assertEqual(thoughts.count("[Task state updated]:"), 1)
        self.assertIn("Next actionable: 2 (2 tasks: 1 done, 0 failed, 0 blocked)", thoughts)
        self.assertNotIn("every open task is blocked", thoughts)
        self.assertNotIn("6 blocked)", thoughts)
        self.assertNotIn("(blocked by", thoughts)
        self.assertNotIn("hold ", thoughts)

    def test_tui_enter_submits_prompt_and_clears_input(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI input rendering")

        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-test-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "3",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.5)
        subprocess.run(["tmux", "send-keys", "-t", server, "time?"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        time.sleep(2)
        output = subprocess.run(
            ["tmux", "capture-pane", "-p", "-t", server],
            check=True,
            capture_output=True,
            text=True,
            timeout=5,
        ).stdout
        self.assertIn("time?", output)
        self.assertIn("done", output)
        self.assertNotIn("time?", output[output.rfind("3. Prompt"):])

    def test_tui_control_w_kills_the_previous_word(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI input editing")

        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-kill-word-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "3",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.5)
        subprocess.run(["tmux", "send-keys", "-t", server, "one two three"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "C-w"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "C-w"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            if endpoint.requests:
                break
            time.sleep(0.1)
        self.assertTrue(endpoint.requests, "TUI did not reach the endpoint")
        content = endpoint.requests[0]["messages"][-1]["content"]
        self.assertEqual(content, "one ")

    def test_tui_control_p_n_move_the_visible_cursor(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI input editing")

        def cursor_position(server):
            result = subprocess.run(
                ["tmux", "display-message", "-p", "-t", server, "#{cursor_y} #{cursor_x}"],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout
            row, column = result.split()
            return int(row), int(column)

        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-cursor-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "3",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.5)
        subprocess.run(["tmux", "send-keys", "-t", server, "one two"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "C-j"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "three four"], check=True)
        time.sleep(0.3)
        # Bottom window: row 19 is the border, the input lines follow.
        self.assertEqual(cursor_position(server), (21, 11))
        subprocess.run(["tmux", "send-keys", "-t", server, "C-p"], check=True)
        time.sleep(0.3)
        self.assertEqual(cursor_position(server), (20, 8))
        subprocess.run(["tmux", "send-keys", "-t", server, "C-p"], check=True)
        time.sleep(0.3)
        self.assertEqual(cursor_position(server), (20, 8))
        subprocess.run(["tmux", "send-keys", "-t", server, "C-n"], check=True)
        time.sleep(0.3)
        self.assertEqual(cursor_position(server), (21, 8))
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            if endpoint.requests:
                break
            time.sleep(0.1)
        self.assertTrue(endpoint.requests, "TUI did not reach the endpoint")
        content = endpoint.requests[0]["messages"][-1]["content"]
        self.assertEqual(content, "one two\nthree four")

    def test_tui_control_p_lands_on_rune_boundaries(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI input editing")

        def cursor_position(server):
            result = subprocess.run(
                ["tmux", "display-message", "-p", "-t", server, "#{cursor_y} #{cursor_x}"],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout
            row, column = result.split()
            return int(row), int(column)

        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-rune-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "3",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.5)
        subprocess.run(["tmux", "send-keys", "-t", server, "你好"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "C-j"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "abcdef"], check=True)
        time.sleep(0.3)
        self.assertEqual(cursor_position(server), (21, 7))
        subprocess.run(["tmux", "send-keys", "-t", server, "C-p"], check=True)
        time.sleep(0.3)
        # Byte column 6 of "你好" is display column 4: the cursor sits at
        # the end of the second rune, not past it or inside it.
        self.assertEqual(cursor_position(server), (20, 5))
        subprocess.run(["tmux", "send-keys", "-t", server, "z"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            if endpoint.requests:
                break
            time.sleep(0.1)
        self.assertTrue(endpoint.requests, "TUI did not reach the endpoint")
        content = endpoint.requests[0]["messages"][-1]["content"]
        self.assertEqual(content, "你好z\nabcdef")

    def test_tui_command_execution_switches_input_to_prompt(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI input rendering")

        endpoint = Endpoint([tool_response("sleep 1"), text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-command-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.5)
        subprocess.run(["tmux", "send-keys", "-t", server, "run command"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        time.sleep(2)
        output = subprocess.run(
            ["tmux", "capture-pane", "-p", "-t", server],
            check=True,
            capture_output=True,
            text=True,
            timeout=5,
        ).stdout
        self.assertIn("Decision (RET submit)", output)
        subprocess.run(["tmux", "send-keys", "-t", server, "a"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        time.sleep(0.2)
        output = subprocess.run(
            ["tmux", "capture-pane", "-p", "-t", server],
            check=True,
            capture_output=True,
            text=True,
            timeout=5,
        ).stdout
        self.assertIn("Prompt (C-J newline, RET submit)", output)

    def test_tui_patch_approval_routes_and_applies(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI patch forwarding")
        with tempfile.TemporaryDirectory() as workspace:
            target = os.path.join(workspace, "app.txt")
            with open(target, "w") as handle:
                handle.write("before\n")
            patch = (
                "app.txt\n"
                "<<<<<<< SEARCH\n"
                "before\n"
                "=======\n"
                "after\n"
                ">>>>>>> REPLACE\n"
            )
            endpoint = Endpoint(
                [
                    named_tool_response("apply_patch", {"patch": patch}),
                    text_response("done"),
                ]
            )
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-patch-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = os.environ.copy()
            environment.update(
                {
                    "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                    "AI_TIMEOUT_SECONDS": "2",
                    "AI_COMMAND_TIMEOUT_SECONDS": "2",
                    "PATH": os.environ["PATH"],
                }
            )
            subprocess.run(
                [
                    "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                    "-n", server, TUI_EXECUTABLE, "tui", "-C", workspace,
                ],
                env=environment,
                check=True,
                timeout=5,
            )
            self.addCleanup(
                quiet_tmux_kill_session, server
            )
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "patch it"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 8
            decision = ""
            output = ""
            while time.monotonic() < deadline:
                output = subprocess.run(
                    ["tmux", "capture-pane", "-p", "-t", server],
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=5,
                ).stdout
                if "Decision (RET submit)" in output:
                    decision = output
                    break
                time.sleep(0.2)
            self.assertTrue(decision, f"patch decision prompt not shown in TUI:\n{output}")
            self.assertIn("Patch decision: a allow", decision)
            subprocess.run(["tmux", "send-keys", "-t", server, "a"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 8
            applied = ""
            while time.monotonic() < deadline:
                output = subprocess.run(
                    ["tmux", "capture-pane", "-p", "-t", server],
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=5,
                ).stdout
                if "patch applied" in output:
                    applied = output
                    break
                time.sleep(0.2)
            self.assertTrue(applied, f"patch result not shown in TUI:\n{output}")
            with open(target) as handle:
                self.assertEqual(handle.read(), "after\n")
            # The follow-up request carrying the tool result races the
            # "patch applied" rendering under load, so poll for it.
            deadline = time.monotonic() + 8
            count = 0
            while time.monotonic() < deadline:
                with endpoint.lock:
                    count = len(endpoint.requests)
                if count >= 2:
                    break
                time.sleep(0.2)
            self.assertEqual(count, 2)

    def test_tui_multiline_banner_matches_input_keys(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI input rendering")

        server = f"ai-tui-banner-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment["AI_API_URL"] = "http://127.0.0.1:1/v1"
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.5)
        output = subprocess.run(
            ["tmux", "capture-pane", "-p", "-t", server],
            check=True,
            capture_output=True,
            text=True,
            timeout=5,
        ).stdout
        self.assertIn("Multiline: C-J newline, Enter submit", output)
        self.assertNotIn("Multiline input ends with an empty line", output)

    def test_tool_round_limit_is_configurable(self):
        result, _ = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            tool_rounds="3",
        )
        self.assertIn("tool rounds: 3", result.stdout)

    def test_invalid_tool_round_limit_is_rejected(self):
        process = subprocess.run(
            [EXECUTABLE],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "AI_TOOL_ROUNDS": "1025",
            },
            timeout=5,
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("AI_TOOL_ROUNDS is invalid", process.stdout + process.stderr)

    def test_tool_round_limit_accepts_long_tasks(self):
        result, _ = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            tool_rounds="512",
        )
        self.assertIn("tool rounds: 512", result.stdout)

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

    # Every response keeps the round loop alive, so the notices land at
    # the configured rounds: soft at 2, final at max-1 = 3, stop at 4.
    def test_wrapup_notice_lands_between_soft_and_final_rounds(self):
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(4)],
            "diagnose\n\n/exit\n\n",
            tool_rounds="4",
            extra_env={"AI_WRAPUP_ROUNDS": "2"},
        )
        self.assertIn("[wrap-up notice sent after 2 tool rounds]", result.stdout)
        self.assertIn("[final-round notice sent]", result.stdout)
        self.assertIn("Stopped after 4 tool rounds", result.stdout)
        self.assertEqual(len(endpoint.requests), 4)
        # The notice rides as the newest user message of the window; the
        # pinned read ledger block (this session listed ".") trails the
        # window, so the last message is that block, not the notice.
        messages = endpoint.requests[2]["messages"]
        self.assertEqual(messages[-1]["role"], "system")
        self.assertIn("[read this session] . (dir)", messages[-1]["content"])
        users = [message for message in messages if message["role"] == "user"]
        self.assertIn("you have already used 2 tool rounds", users[-1]["content"])
        messages = endpoint.requests[3]["messages"]
        self.assertEqual(messages[-1]["role"], "system")
        users = [message for message in messages if message["role"] == "user"]
        self.assertIn("last response before the 4-round limit", users[-1]["content"])
        # Earlier requests carry no notice.
        for request in endpoint.requests[:2]:
            for message in request["messages"]:
                self.assertNotIn("SYSTEM NOTICE", message.get("content") or "")

    def test_wrapup_notice_names_a_reading_stall(self):
        # Endless reading is the drift the wrap-up guard exists for, so
        # the soft notice names it when no patch has landed: the screen
        # suffix marks it and the notice carries the stall clause.
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(4)],
            "diagnose\n\n/exit\n\n",
            tool_rounds="4",
            extra_env={"AI_WRAPUP_ROUNDS": "2"},
        )
        self.assertIn(
            "[wrap-up notice sent after 2 tool rounds] (no patch applied yet)",
            result.stdout,
        )
        messages = endpoint.requests[2]["messages"]
        users = [message for message in messages if message["role"] == "user"]
        self.assertIn("you have already used 2 tool rounds", users[-1]["content"])
        self.assertIn(
            "You have not applied a patch yet: if this task calls for "
            "changes, land the first one now.",
            users[-1]["content"],
        )

    def test_wrapup_notice_standard_text_once_a_patch_landed(self):
        # A landed patch proves the session is not stalled in reading, so
        # the soft notice stays the generic budget warning.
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
            [
                named_tool_response("apply_patch", {"patch": patch}),
                named_tool_response("list_dir", {"path": "."}),
                named_tool_response("list_dir", {"path": "."}),
                named_tool_response("list_dir", {"path": "."}),
            ],
            full_access=True,
            exec_prompt="diagnose",
            tool_rounds="4",
            extra_env={"AI_WRAPUP_ROUNDS": "2"},
            workspace=workspace,
        )
        self.assertIn("[wrap-up notice sent after 2 tool rounds]", result.stdout)
        self.assertNotIn("(no patch applied yet)", result.stdout)
        messages = endpoint.requests[2]["messages"]
        users = [message for message in messages if message["role"] == "user"]
        self.assertIn("you have already used 2 tool rounds", users[-1]["content"])
        self.assertNotIn("You have not applied a patch yet", users[-1]["content"])

    # The final-round notice follows the round limit, not the wrapup
    # threshold: any turn that reaches its last allowed round is warned,
    # because the model would otherwise be cut off mid-stride. So silence
    # needs a turn that simply finishes far below both marks.
    def test_wrapup_notices_stay_silent_below_threshold(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("list_dir", {"path": "."}),
                named_tool_response("list_dir", {"path": "."}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
        )
        self.assertNotIn("wrap-up notice", result.stdout)
        self.assertNotIn("final-round notice", result.stdout)
        self.assertIn("done", result.stdout)
        self.assertEqual(len(endpoint.requests), 3)
        for request in endpoint.requests:
            for message in request["messages"]:
                self.assertNotIn("SYSTEM NOTICE", message.get("content") or "")

    def test_wrapup_notices_can_be_disabled(self):
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(4)],
            "diagnose\n\n/exit\n\n",
            tool_rounds="4",
            extra_env={"AI_WRAPUP_ROUNDS": "0"},
        )
        self.assertNotIn("wrap-up notice", result.stdout)
        self.assertNotIn("final-round notice", result.stdout)
        self.assertIn("Stopped after 4 tool rounds", result.stdout)
        for request in endpoint.requests:
            for message in request["messages"]:
                self.assertNotIn("SYSTEM NOTICE", message.get("content") or "")

    def make_home(self, text=None, mode=0o600):
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        if text is not None:
            os.makedirs(os.path.join(home, ".ai"))
            path = os.path.join(home, ".ai", "config")
            with open(path, "w", encoding="utf-8") as handle:
                handle.write(text)
            os.chmod(path, mode)
        return home

    def run_config_agent(self, home, text="diagnose\n\n/exit\n\n"):
        return self.run_agent(
            [text_response("done")],
            text,
            extra_env={"HOME": home},
        )

    def test_config_file_supplies_settings(self):
        home = self.make_home('# comment\n\nAI_MODEL = "quoted model"\nAI_TOOL_ROUNDS = 7\n')
        result, _ = self.run_config_agent(home)
        self.assertIn("Model: quoted model", result.stdout)
        self.assertIn("tool rounds: 7", result.stdout)

    def test_config_file_supplies_thinking_effort(self):
        home = self.make_home("AI_THINKING=high\n")
        result, endpoint = self.run_config_agent(home)
        self.assertIn("thinking: high", result.stdout)
        self.assertEqual(endpoint.requests[0]["reasoning_effort"], "high")

    def test_think_flag_wins_over_config_file(self):
        home = self.make_home("AI_THINKING=low\n")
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

    def test_config_file_duplicate_key_last_wins(self):
        home = self.make_home("AI_MODEL=first\nAI_MODEL=second\n")
        result, _ = self.run_config_agent(home)
        self.assertIn("Model: second", result.stdout)

    def test_config_file_environment_wins(self):
        home = self.make_home("AI_MODEL=file-model\n")
        result, _ = self.run_config_agent(home)
        self.assertIn("Model: file-model", result.stdout)
        result, _ = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            extra_env={"HOME": home, "AI_MODEL": "env-model"},
        )
        self.assertIn("Model: env-model", result.stdout)
        self.assertNotIn("file-model", result.stdout)

    def test_config_file_flag_wins_over_file_and_environment(self):
        home = self.make_home("AI_MODEL=file-model\n")
        result, _ = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            model="flag-model",
            extra_env={"HOME": home, "AI_MODEL": "env-model"},
        )
        self.assertIn("Model: flag-model", result.stdout)

    def test_config_file_missing_is_silent(self):
        home = self.make_home()
        result, _ = self.run_config_agent(home)
        self.assertIn("tool rounds: 128", result.stdout)
        self.assertNotIn(".ai/config", result.stdout + result.stderr)

    def test_config_file_unknown_key_is_rejected(self):
        home = self.make_home("AI_MODELL=x\n")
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

    def test_config_file_malformed_line_is_rejected(self):
        home = self.make_home("AI_MODEL=ok\njust a line\n")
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
        self.assertIn("malformed line", process.stderr)

    def test_config_file_values_pass_through_validation(self):
        home = self.make_home("AI_TOOL_ROUNDS=1025\n")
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

    def test_config_file_api_key_permission_warning(self):
        home = self.make_home("AI_API_KEY=secret\n", mode=0o644)
        result, _ = self.run_config_agent(home)
        self.assertIn("world-readable", result.stderr)
        os.chmod(os.path.join(home, ".ai", "config"), 0o600)
        result, _ = self.run_config_agent(home)
        self.assertNotIn("world-readable", result.stderr)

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
        path = os.path.join(home, ".ai", "config")
        with open(path, encoding="utf-8") as handle:
            content = handle.read()
        self.assertIn("#AI_MODEL=glm-5.3", content)
        self.assertTrue(content.startswith("#"))
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)
        self.assertEqual(os.stat(os.path.join(home, ".ai")).st_mode & 0o777, 0o700)
        # Every template line is commented, so running against the fresh
        # file leaves every default in place.
        result, _ = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            extra_env={"HOME": home},
        )
        self.assertIn("tool rounds: 128", result.stdout)

    def test_init_config_refuses_overwrite(self):
        home = self.make_home("AI_MODEL=keep\n")
        process = subprocess.run(
            [EXECUTABLE, "--init-config"],
            text=True,
            capture_output=True,
            env={"PATH": os.environ["PATH"], "HOME": home},
            timeout=5,
        )
        self.assertEqual(process.returncode, 1)
        self.assertIn("already exists", process.stderr)
        with open(os.path.join(home, ".ai", "config"), encoding="utf-8") as handle:
            self.assertEqual(handle.read(), "AI_MODEL=keep\n")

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

    # The TUI parses --init-config before initscr, so it must write the
    # template and exit instead of starting the interface; the timeout
    # fails the test if the process ever enters the TUI loop.
    def test_tui_init_config_writes_private_template(self):
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        process = subprocess.run(
            [EXECUTABLE, "tui", "--init-config"],
            text=True,
            capture_output=True,
            env={"PATH": os.environ["PATH"], "HOME": home},
            timeout=5,
        )
        self.assertEqual(process.returncode, 0)
        self.assertIn("wrote", process.stdout)
        path = os.path.join(home, ".ai", "config")
        with open(path, encoding="utf-8") as handle:
            content = handle.read()
        self.assertIn("#AI_MODEL=glm-5.3", content)
        self.assertTrue(content.startswith("#"))
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)
        self.assertEqual(os.stat(os.path.join(home, ".ai")).st_mode & 0o777, 0o700)

    def test_tui_init_config_refuses_overwrite(self):
        home = self.make_home("AI_MODEL=keep\n")
        process = subprocess.run(
            [EXECUTABLE, "tui", "--init-config"],
            text=True,
            capture_output=True,
            env={"PATH": os.environ["PATH"], "HOME": home},
            timeout=5,
        )
        self.assertEqual(process.returncode, 1)
        self.assertIn("already exists", process.stderr)
        with open(os.path.join(home, ".ai", "config"), encoding="utf-8") as handle:
            self.assertEqual(handle.read(), "AI_MODEL=keep\n")

    def test_global_skill_loads_and_injects(self):
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        self.write_skill(os.path.join(home, ".ai", "skills"))
        result, endpoint = self.run_agent(
            [text_response("done")],
            "/skill dummy\n\nhello\n\n/exit\n\n",
            extra_env={"HOME": home},
        )
        self.assertIn("[skill] dummy added to the context", result.stdout)
        system = self.system_content(endpoint)
        self.assertIn("dummy: Pretend deployment helper", system)
        self.assertIn(os.path.join(home, ".ai", "skills"), system)
        self.assertIn("(user)", system)
        self.assertIn("Follow the dummy plan.", system)

    def test_project_skill_wins_over_global(self):
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        self.write_skill(
            os.path.join(home, ".ai", "skills"),
            description="Global deployment helper",
            body="Follow the global plan.\n",
        )
        with tempfile.TemporaryDirectory() as workspace:
            self.write_dummy_skill(workspace)
            result, endpoint = self.run_agent(
                [text_response("done")],
                "/skill dummy\n\nhello\n\n/exit\n\n",
                cwd=workspace,
                extra_env={"HOME": home},
            )
        system = self.system_content(endpoint)
        self.assertIn("Pretend deployment helper", system)
        self.assertNotIn("Global deployment helper", system)
        self.assertIn("Follow the dummy plan.", system)
        self.assertNotIn("Follow the global plan.", system)
        # The winning skill is a project one, so the message stays
        # project-only: no user path, no (user) marker.
        self.assertNotIn(home, system)

    def test_skill_budget_overflow_is_visible(self):
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        skills_root = os.path.join(home, ".ai", "skills")
        for index in range(65):
            self.write_skill(skills_root, name=f"s{index:02d}", description="d", body="b\n")
        result, endpoint = self.run_agent(
            [text_response("done")],
            "hello\n\n/exit\n\n",
            extra_env={"HOME": home},
        )
        self.assertIn("1 skill skipped", result.stderr)
        self.assertIn("the budget is 64", result.stderr)
        self.assertEqual(self.system_content(endpoint).count("- s"), 64)

    def test_skill_budget_keeps_project_skills_first(self):
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        skills_root = os.path.join(home, ".ai", "skills")
        for index in range(70):
            self.write_skill(skills_root, name=f"s{index:02d}", description="d", body="b\n")
        with tempfile.TemporaryDirectory() as workspace:
            project_root = os.path.join(workspace, ".agents", "skills")
            self.write_skill(project_root, name="p1", description="pd", body="pb\n")
            self.write_skill(project_root, name="p2", description="pd", body="pb\n")
            result, endpoint = self.run_agent(
                [text_response("done")],
                "hello\n\n/exit\n\n",
                cwd=workspace,
                extra_env={"HOME": home},
            )
        self.assertIn("8 skills skipped", result.stderr)
        system = self.system_content(endpoint)
        self.assertIn("p1: pd", system)
        self.assertIn("p2: pd", system)
        self.assertEqual(system.count("- s"), 62)

    def write_skill(self, root, name="dummy", description="Pretend deployment helper", body="Follow the dummy plan.\n"):
        skill_dir = os.path.join(root, name)
        os.makedirs(skill_dir)
        with open(os.path.join(skill_dir, "SKILL.md"), "w", encoding="utf-8") as handle:
            handle.write(
                "---\n"
                f"name: {name}\n"
                f"description: {description}\n"
                "---\n"
                f"{body}"
            )

    def write_dummy_skill(self, workspace):
        self.write_skill(os.path.join(workspace, ".agents", "skills"))

    def system_content(self, endpoint):
        return "".join(
            message.get("content", "")
            for message in endpoint.requests[0]["messages"]
            if message["role"] == "system"
        )

    def test_skills_listing_reaches_model(self):
        with tempfile.TemporaryDirectory() as workspace:
            self.write_dummy_skill(workspace)
            result, endpoint = self.run_agent(
                [text_response("done")],
                "hello\n\n/exit\n\n",
                cwd=workspace,
            )
        system = self.system_content(endpoint)
        self.assertIn("dummy: Pretend deployment helper", system)
        self.assertIn("SKILL.md", system)

    def test_skill_command_injects_body(self):
        with tempfile.TemporaryDirectory() as workspace:
            self.write_dummy_skill(workspace)
            result, endpoint = self.run_agent(
                [text_response("done")],
                "/skill dummy\n\nhello\n\n/exit\n\n",
                cwd=workspace,
            )
        self.assertIn("[skill] dummy added to the context", result.stdout)
        system = self.system_content(endpoint)
        self.assertIn("Follow the dummy plan.", system)

    def read_session(self, workspace, name="session.jsonl"):
        path = os.path.join(self.session_store(workspace), name)
        with open(path, encoding="utf-8") as handle:
            return [json.loads(line) for line in handle if line.strip()]

    def test_session_file_records_transcript(self):
        with tempfile.TemporaryDirectory() as workspace:
            result, endpoint = self.run_agent(
                [text_response("hi there")],
                "hello\n\n/exit\n\n",
                cwd=workspace,
                flags=("-S", "session"),
            )
            self.assertIn("hi there", result.stdout)
            self.assertIn(
                f"Session: {self.session_store(workspace)}/session.jsonl",
                result.stdout,
            )
            # The workspace itself is never written to: no .ai appears.
            self.assertEqual(os.listdir(workspace), [])
            lines = self.read_session(workspace)
        self.assertEqual([line["role"] for line in lines], ["user", "assistant"])
        self.assertEqual(lines[0]["content"], "hello")
        self.assertEqual(lines[1]["content"], "hi there")

    def test_session_file_excludes_system_messages(self):
        with tempfile.TemporaryDirectory() as workspace:
            self.run_agent(
                [text_response("done")],
                "hello\n\n/exit\n\n",
                cwd=workspace,
                flags=("-S", "session"),
            )
            lines = self.read_session(workspace)
        self.assertTrue(lines)
        self.assertTrue(all(line["role"] != "system" for line in lines))

    def test_session_log_round_trips_file_tool_calls(self):
        workspace = self.make_workspace({"notes.txt": "hello\n"})
        self.run_agent(
            [
                named_tool_response("read_file", {"path": "notes.txt"}),
                text_response("done"),
            ],
            "read the notes\n\n\n/exit\n\n",
            cwd=workspace,
            flags=("-S", "session"),
        )
        lines = self.read_session(workspace)
        tool_messages = [line for line in lines if line.get("tool_calls")]
        self.assertEqual(len(tool_messages), 1)
        self.assertEqual(
            tool_messages[0]["tool_calls"][0]["function"]["name"], "read_file"
        )
        self.assertEqual(
            json.loads(tool_messages[0]["tool_calls"][0]["function"]["arguments"]),
            {"path": "notes.txt", "offset": 1, "limit": 0},
        )
        result, endpoint = self.run_agent(
            [text_response("ok")],
            "again\n\n/exit\n\n",
            cwd=workspace,
            flags=("--continue",),
        )
        self.assertIn("[session] resumed", result.stdout)
        replayed = [
            call
            for message in endpoint.requests[0]["messages"]
            if message.get("tool_calls")
            for call in message["tool_calls"]
        ]
        self.assertEqual(replayed[0]["function"]["name"], "read_file")
        self.assertEqual(
            json.loads(replayed[0]["function"]["arguments"])["path"], "notes.txt"
        )

    def test_continue_resumes_previous_conversation(self):
        with tempfile.TemporaryDirectory() as workspace:
            self.run_agent(
                [text_response("earlier reply")],
                "hello\n\n/exit\n\n",
                cwd=workspace,
                flags=("-S", "session"),
            )
            result, endpoint = self.run_agent(
                [text_response("fresh reply")],
                "again\n\n/exit\n\n",
                cwd=workspace,
                flags=("--continue",),
            )
        self.assertIn(
            f"[session] resumed 2 messages from {self.session_store(workspace)}/session.jsonl",
            result.stdout,
        )
        self.assertIn("fresh reply", result.stdout)
        messages = endpoint.requests[0]["messages"]
        self.assertEqual(
            [message["content"] for message in messages if message["role"] == "user"],
            ["hello", "again"],
        )
        self.assertIn("earlier reply", "".join(m.get("content") or "" for m in messages))

    def test_continue_without_session_starts_fresh(self):
        with tempfile.TemporaryDirectory() as workspace:
            result, endpoint = self.run_agent(
                [text_response("ok")],
                "hello\n\n/exit\n\n",
                cwd=workspace,
                flags=("--continue",),
            )
        self.assertIn(
            f"[session] no previous session in {self.session_store(workspace)}; starting fresh",
            result.stdout,
        )
        self.assertEqual(len(endpoint.requests), 1)
        self.assertFalse(os.path.exists(os.path.join(workspace, ".ai")))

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

    def test_named_session_writes_transcript(self):
        with tempfile.TemporaryDirectory() as workspace:
            result, endpoint = self.run_agent(
                [text_response("named reply")],
                "hello\n\n/exit\n\n",
                cwd=workspace,
                flags=("-S", "work"),
            )
            self.assertIn(
                f"Session: {self.session_store(workspace)}/work.jsonl", result.stdout
            )
            lines = self.read_session(workspace, "work.jsonl")
        self.assertEqual([line["role"] for line in lines], ["user", "assistant"])
        self.assertEqual(lines[1]["content"], "named reply")

    def test_named_session_continue_round_trips(self):
        with tempfile.TemporaryDirectory() as workspace:
            self.run_agent(
                [text_response("earlier reply")],
                "first\n\n/exit\n\n",
                cwd=workspace,
                flags=("-S", "work"),
            )
            result, endpoint = self.run_agent(
                [text_response("later reply")],
                "second\n\n/exit\n\n",
                cwd=workspace,
                flags=("-S", "work", "--continue"),
            )
        self.assertIn(
            f"[session] resumed 2 messages from {self.session_store(workspace)}/work.jsonl",
            result.stdout,
        )
        users = [
            message["content"]
            for message in endpoint.requests[0]["messages"]
            if message["role"] == "user"
        ]
        self.assertEqual(users, ["first", "second"])
        self.assertIn(
            "earlier reply",
            "".join(m.get("content") or "" for m in endpoint.requests[0]["messages"]),
        )

    def test_named_session_missing_starts_fresh_and_records(self):
        with tempfile.TemporaryDirectory() as workspace:
            result, endpoint = self.run_agent(
                [text_response("fresh reply")],
                "hello\n\n/exit\n\n",
                cwd=workspace,
                flags=("-S", "work", "--continue"),
            )
            self.assertIn(
                f"[session] no previous session in {self.session_store(workspace)}/work.jsonl; starting fresh",
                result.stdout,
            )
            lines = self.read_session(workspace, "work.jsonl")
        self.assertEqual([line["role"] for line in lines], ["user", "assistant"])
        self.assertEqual(lines[1]["content"], "fresh reply")

    def test_continue_alone_picks_newest_session(self):
        with tempfile.TemporaryDirectory() as workspace:
            self.run_agent(
                [text_response("alpha reply")],
                "alpha\n\n/exit\n\n",
                cwd=workspace,
                flags=("-S", "alpha"),
            )
            # stat's mtime has one-second resolution, so pin alpha to a
            # strictly older timestamp instead of relying on creation order.
            os.utime(
                os.path.join(self.session_store(workspace), "alpha.jsonl"), (1, 1)
            )
            self.run_agent(
                [text_response("beta reply")],
                "beta\n\n/exit\n\n",
                cwd=workspace,
                flags=("-S", "beta"),
            )
            result, endpoint = self.run_agent(
                [text_response("fresh reply")],
                "gamma\n\n/exit\n\n",
                cwd=workspace,
                flags=("--continue",),
            )
        self.assertIn(
            f"[session] resumed 2 messages from {self.session_store(workspace)}/beta.jsonl",
            result.stdout,
        )
        users = [
            message["content"]
            for message in endpoint.requests[0]["messages"]
            if message["role"] == "user"
        ]
        self.assertEqual(users, ["beta", "gamma"])

    def test_resume_replays_tools_legacy_plan_and_skips_torn_line(self):
        with tempfile.TemporaryDirectory() as workspace:
            path = os.path.join(workspace, "custom.jsonl")
            with open(path, "w", encoding="utf-8") as handle:
                handle.write(
                    '{"role":"user","content":"list files"}\n'
                    '{"role":"assistant","content":null,"tool_calls":[{"id":"c1",'
                    '"type":"function","function":{"name":"run_terminal_command",'
                    '"arguments":"{\\"command\\":\\"ls\\"}"}}]}\n'
                    '{"role":"tool","tool_call_id":"c1","content":"file1\\nfile2"}\n'
                    '{"role":"_plan","content":"1. list files\\n2. done"}\n'
                    '{"role":"user","content":"torn line no newline'
                )
            result, endpoint = self.run_agent(
                [text_response("done")],
                "next\n\n/exit\n\n",
                cwd=workspace,
                flags=("--resume", "custom.jsonl"),
            )
            self.assertIn("[session] resumed 3 messages from custom.jsonl", result.stdout)
            messages = endpoint.requests[0]["messages"]
            users = [message for message in messages if message["role"] == "user"]
            self.assertEqual(users[-1]["content"], "next")
            tool = next(m for m in messages if m["role"] == "tool")
            self.assertEqual(tool["content"], "file1\nfile2")
            self.assertTrue(any(m.get("tool_calls") for m in messages))
            system = self.system_content(endpoint)
            self.assertIn("CURRENT TASK PLAN", system)
            self.assertIn("1. list files", system)
            with open(path, encoding="utf-8") as handle:
                saved = handle.read()
        self.assertTrue(saved.endswith('{"role":"assistant","content":"done"}\n'))
        self.assertIn('\n{"role":"user","content":"next"}\n', saved)
        self.assertNotIn("torn line no newline{", saved)

    # -- Session listing and pruning (--list / --prune) ------------------

    def run_session_verb(self, args, workspace):
        # --list and --prune settle before the endpoint or the TUI is
        # ever touched, so a bare PATH environment is enough besides the
        # HOME the store derives from. stdin is pinned to /dev/null so a
        # stray confirmation prompt can never camp on whatever terminal
        # this suite runs under.
        return subprocess.run(
            [EXECUTABLE, "-C", workspace, *args],
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            env={"PATH": os.environ["PATH"], "HOME": self.scratch_home()},
            timeout=10,
        )

    def run_tui_session_verb(self, args, workspace):
        # The TUI parses its own flag set, so the verbs settle there too
        # -- before any screen exists, which is why no TERM or tty is
        # needed to drive them.
        return subprocess.run(
            [EXECUTABLE, "tui", "-C", workspace, *args],
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            env={"PATH": os.environ["PATH"], "HOME": self.scratch_home()},
            timeout=10,
        )

    def make_session_workspace(self, sessions):
        # Throwaway workspace whose session store holds the named
        # session files; each value is (content, mtime). An integer pins
        # the file to that epoch second so the 30-day cutoff lands
        # strictly between the stale and fresh entries, and None leaves
        # the creation time, which is always newer than the cutoff.
        workspace = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, workspace, ignore_errors=True)
        sessions_dir = self.session_store(workspace)
        os.makedirs(sessions_dir)
        for name, (content, mtime) in sessions.items():
            path = os.path.join(sessions_dir, name)
            with open(path, "w", encoding="utf-8") as handle:
                handle.write(content)
            if mtime is not None:
                os.utime(path, (mtime, mtime))
        return workspace

    def drain_pty(self, master):
        # Suck the pty dry once the child has exited: leftover bytes
        # come back, and the read raises after the last slave side
        # closes, which ends the loop.
        data = b""
        while True:
            try:
                chunk = os.read(master, 4096)
            except OSError:
                break
            if not chunk:
                break
            data += chunk
        return data

    def prune_on_pty(self, workspace, answer, prefix=()):
        # The prune confirmation reads the terminal, so the agent runs
        # on a private pty claimed as its controlling terminal -- the
        # same handoff the interactive tests make. prefix slips "tui"
        # in front to drive the same verb through the TUI entry point.
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE, *prefix, "-C", workspace, "--prune", "30d"],
            stdin=slave,
            stdout=slave,
            stderr=slave,
            env={"PATH": os.environ["PATH"], "HOME": self.scratch_home()},
            preexec_fn=claim_pty_controlling_terminal,
        )
        os.close(slave)
        register_pty_cleanup(self, process, master)
        output = read_until(master, b"older than 30 days? [y/N]", 10)
        if b"older than 30 days? [y/N]" not in output:
            self.fail(f"prune prompt never appeared; saw {output!r}")
        os.write(master, answer)
        process.wait(timeout=10)
        output += self.drain_pty(master)
        self.assertEqual(process.returncode, 0)
        return output

    def test_list_sessions_newest_first_with_line_counts(self):
        # One row per .jsonl session, newest mtime first, with the
        # legacy session.jsonl competing on mtime like any other file
        # and non-jsonl neighbors left out entirely.
        workspace = self.make_session_workspace({
            "alpha.jsonl": ("one\n", 1),
            "session.jsonl": ("legacy\nlegacy2\n", 2000),
            "beta.jsonl": ("b1\nb2\nb3\n", None),
        })
        open(os.path.join(self.session_store(workspace), "notes.txt"), "w").close()
        result = self.run_session_verb(["--list"], workspace)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stderr, "")
        rows = result.stdout.splitlines()
        self.assertEqual(len(rows), 3)
        self.assertEqual(
            [row.split()[0] for row in rows],
            ["beta", "session", "alpha"],
        )
        by_name = {row.split()[0]: row for row in rows}
        self.assertIn("3 lines", by_name["beta"])
        self.assertIn("9 B", by_name["beta"])
        self.assertIn("2 lines", by_name["session"])
        self.assertIn("15 B", by_name["session"])
        self.assertIn("1 lines", by_name["alpha"])
        self.assertIn("4 B", by_name["alpha"])
        self.assertNotIn("notes", result.stdout)

    def test_list_without_sessions_reports_empty(self):
        # A store holding only non-session files and a workspace with no
        # store at all are both the same quiet empty listing naming the
        # directory, not errors.
        workspace = self.make_session_workspace({})
        open(os.path.join(self.session_store(workspace), "readme.txt"), "w").close()
        result = self.run_session_verb(["--list"], workspace)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stderr, "")
        self.assertIn(
            f"[session] no sessions in {self.session_store(workspace)}",
            result.stdout,
        )
        missing = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, missing, ignore_errors=True)
        result = self.run_session_verb(["--list"], missing)
        self.assertEqual(result.returncode, 0)
        self.assertIn(
            f"[session] no sessions in {self.session_store(missing)}",
            result.stdout,
        )

    def test_prune_accepts_and_removes_only_stale_sessions(self):
        # Answering y removes exactly the two sessions past the cutoff
        # (the per-file lines follow scan order, not a sort) and keeps
        # the fresh one, behind a plural-worded prompt.
        workspace = self.make_session_workspace({
            "older-a.jsonl": ("a\n", 1),
            "older-b.jsonl": ("b\n", 2),
            "current.jsonl": ("c\n", None),
        })
        output = self.prune_on_pty(workspace, b"y\r")
        self.assertIn(b"prune 2 sessions older than 30 days? [y/N]", output)
        self.assertIn(
            f"[session] pruned {self.session_store(workspace)}/older-a.jsonl".encode(),
            output,
        )
        self.assertIn(
            f"[session] pruned {self.session_store(workspace)}/older-b.jsonl".encode(),
            output,
        )
        self.assertEqual(os.listdir(self.session_store(workspace)), ["current.jsonl"])

    def test_prune_decline_keeps_every_session(self):
        # Answering n keeps every file, reports the cancellation, and
        # still exits 0.
        workspace = self.make_session_workspace({
            "stale.jsonl": ("s\n", 1),
            "current.jsonl": ("c\n", None),
        })
        output = self.prune_on_pty(workspace, b"n\r")
        self.assertIn(b"prune 1 session older than 30 days? [y/N]", output)
        self.assertIn(b"[session] prune cancelled", output)
        self.assertEqual(
            sorted(os.listdir(self.session_store(workspace))),
            ["current.jsonl", "stale.jsonl"],
        )

    def test_prune_without_candidates_is_silent_success(self):
        # Nothing past the cutoff means no prompt at all: the verb
        # exits 0 with no output, with or without the d suffix on the
        # days, and a workspace with no store is the same quiet success.
        workspace = self.make_session_workspace({"current.jsonl": ("c\n", None)})
        for days in ("30d", "30", "456d"):
            with self.subTest(days=days):
                result = self.run_session_verb(["--prune", days], workspace)
                self.assertEqual(result.returncode, 0)
                self.assertEqual(result.stdout, "")
                self.assertEqual(result.stderr, "")
        self.assertTrue(
            os.path.exists(os.path.join(self.session_store(workspace), "current.jsonl"))
        )
        missing = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, missing, ignore_errors=True)
        result = self.run_session_verb(["--prune", "30d"], missing)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")
        self.assertEqual(result.stderr, "")

    def test_prune_without_controlling_terminal_fails_safely(self):
        # Piped stdin with no controlling terminal cannot confirm, so
        # the prune refuses with an error on stdout, exits 1, and
        # leaves the stale session on disk.
        workspace = self.make_session_workspace({"stale.jsonl": ("s\n", 1)})
        result = subprocess.run(
            [EXECUTABLE, "-C", workspace, "--prune", "30d"],
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            env={"PATH": os.environ["PATH"], "HOME": self.scratch_home()},
            start_new_session=True,
            timeout=10,
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn(
            "error: prune confirmation needs /dev/tty when stdin is piped",
            result.stdout,
        )
        self.assertEqual(result.stderr, "")
        self.assertTrue(
            os.path.exists(os.path.join(self.session_store(workspace), "stale.jsonl"))
        )

    def test_session_verbs_reject_conflicting_flags(self):
        # --list and --prune are terminal verbs: every mix with
        # -S/--continue/--resume, with each other, or with a second or
        # malformed --prune is a usage error on stderr with exit 2.
        stands_alone = "error: --list stands alone; it excludes -S, --continue, and --resume"
        prune_alone = "error: --prune stands alone; it excludes -S, --continue, and --resume"
        duplicate = "error: --prune may only be supplied once and excludes --list"
        needs_days = "error: --prune requires a number of days, e.g. --prune 30d"
        cases = [
            (["--list", "-S", "w"], stands_alone),
            (["-S", "w", "--list"], stands_alone),
            (["--resume", "f.jsonl", "--list"], stands_alone),
            (["--list", "--resume", "f.jsonl"], stands_alone),
            (["--continue", "--list"], stands_alone),
            (["--list", "--continue"], stands_alone),
            (["-S", "w", "--prune", "30d"], prune_alone),
            (["--prune", "30d", "-S", "w"], prune_alone),
            (["--prune", "30d", "--continue"], prune_alone),
            (["--prune", "30d", "--resume", "f.jsonl"], prune_alone),
            (["--resume", "f.jsonl", "--prune", "30d"], prune_alone),
            (["--list", "--prune", "7d"], duplicate),
            (["--prune", "7d", "--prune", "7d"], duplicate),
            (["--prune"], needs_days),
            (["--prune", "abc"], needs_days),
            (["--prune", "0"], needs_days),
        ]
        workspace = self.make_session_workspace({})
        for args, message in cases:
            with self.subTest(args=args):
                result = self.run_session_verb(args, workspace)
                self.assertEqual(result.returncode, 2)
                self.assertEqual(result.stdout, "")
                self.assertIn(message, result.stderr)

    def test_tui_list_sessions_matches_backend_verb(self):
        # The TUI entry point runs the same listing, before any screen
        # exists: same rows, same order, same exit status as `ai --list`.
        workspace = self.make_session_workspace({
            "alpha.jsonl": ("one\n", 1),
            "session.jsonl": ("legacy\nlegacy2\n", 2000),
            "beta.jsonl": ("b1\nb2\nb3\n", None),
        })
        backend = self.run_session_verb(["--list"], workspace)
        tui = self.run_tui_session_verb(["--list"], workspace)
        self.assertEqual(tui.returncode, 0)
        self.assertEqual(tui.stderr, "")
        self.assertEqual(tui.stdout, backend.stdout)

    def test_tui_prune_accepts_on_pty(self):
        # Driving --prune through `ai tui` still confirms on the
        # terminal and deletes exactly the stale sessions; the screen
        # never starts, so the prompt and report are plain lines.
        workspace = self.make_session_workspace({
            "older-a.jsonl": ("a\n", 1),
            "current.jsonl": ("c\n", None),
        })
        output = self.prune_on_pty(workspace, b"y\r", prefix=("tui",))
        self.assertIn(b"prune 1 session older than 30 days? [y/N]", output)
        self.assertIn(
            f"[session] pruned {self.session_store(workspace)}/older-a.jsonl".encode(),
            output,
        )
        self.assertEqual(os.listdir(self.session_store(workspace)), ["current.jsonl"])

    def test_tui_prune_without_candidates_is_silent_success(self):
        # Nothing past the cutoff means the TUI verb exits 0 with no
        # output and no screen, and a workspace with no store is the
        # same quiet success.
        workspace = self.make_session_workspace({"current.jsonl": ("c\n", None)})
        result = self.run_tui_session_verb(["--prune", "30d"], workspace)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")
        self.assertEqual(result.stderr, "")
        missing = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, missing, ignore_errors=True)
        result = self.run_tui_session_verb(["--prune", "30d"], missing)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")

    def test_tui_session_verbs_reject_conflicting_flags(self):
        # The TUI parser rejects the same mixes the backend rejects,
        # whatever the argument order, as usage errors on stderr with
        # exit 2.
        stands_alone = "error: --list stands alone; it excludes -S, --continue, and --resume"
        prune_alone = "error: --prune stands alone; it excludes -S, --continue, and --resume"
        duplicate = "error: --prune may only be supplied once and excludes --list"
        needs_days = "error: --prune requires a number of days, e.g. --prune 30d"
        cases = [
            (["--list", "-S", "w"], stands_alone),
            (["-S", "w", "--list"], stands_alone),
            (["--continue", "--prune", "30d"], prune_alone),
            (["--prune", "30d", "--resume", "f.jsonl"], prune_alone),
            (["--list", "--prune", "7d"], duplicate),
            (["--prune", "abc"], needs_days),
            (["--prune", "0"], needs_days),
        ]
        workspace = self.make_session_workspace({})
        for args, message in cases:
            with self.subTest(args=args):
                result = self.run_tui_session_verb(args, workspace)
                self.assertEqual(result.returncode, 2)
                self.assertEqual(result.stdout, "")
                self.assertIn(message, result.stderr)

    def test_session_store_is_per_workspace_under_home(self):
        # -S writes into $HOME/.ai/projects/<workspace-slug>/ and never
        # into the workspace itself: the store levels this run creates
        # are private, and the same -S name in a second workspace is an
        # independent session that each --list shows only its own side
        # of.
        first = self.make_workspace({})
        second = self.make_workspace({})
        self.run_agent(
            [text_response("first reply")],
            "hello\n\n/exit\n\n",
            workspace=first,
            flags=("-S", "work"),
        )
        self.run_agent(
            [text_response("second reply")],
            "hello\n\n/exit\n\n",
            workspace=second,
            flags=("-S", "work"),
        )
        first_file = os.path.join(self.session_store(first), "work.jsonl")
        second_file = os.path.join(self.session_store(second), "work.jsonl")
        self.assertTrue(os.path.exists(first_file))
        self.assertTrue(os.path.exists(second_file))
        self.assertEqual(os.listdir(first), [])
        self.assertEqual(os.listdir(second), [])
        self.assertEqual(os.stat(self.session_store(first)).st_mode & 0o777, 0o700)
        self.assertEqual(os.stat(self.session_store(second)).st_mode & 0o777, 0o700)
        for listing_workspace, expected in ((first, "first reply"), (second, "second reply")):
            with self.subTest(workspace=listing_workspace):
                listing = self.run_session_verb(["--list"], listing_workspace)
                self.assertEqual(listing.returncode, 0)
                rows = listing.stdout.splitlines()
                self.assertEqual(len(rows), 1)
                self.assertEqual(rows[0].split()[0], "work")
                # What --list found is the store's own file, not the
                # other workspace's.
                with open(os.path.join(self.session_store(listing_workspace), "work.jsonl"), encoding="utf-8") as handle:
                    self.assertIn(expected, handle.read())

    def test_session_without_home_is_a_clean_error(self):
        # A run that asks for a session but has no HOME ends before any
        # request: exit 2 with the message on stderr, nothing written.
        # --continue fails the same way when the store cannot be
        # located, instead of silently continuing without one.
        workspace = self.make_workspace({})
        for flags in (["-S", "work"], ["--continue"]):
            with self.subTest(flags=flags):
                result = subprocess.run(
                    [EXECUTABLE, "-C", workspace, *flags, "-exec", "hi"],
                    capture_output=True,
                    text=True,
                    stdin=subprocess.DEVNULL,
                    env={"PATH": os.environ["PATH"]},
                    timeout=10,
                )
                self.assertEqual(result.returncode, 2)
                self.assertIn(
                    "error: HOME is not set; session transcripts live under ~/.ai/projects",
                    result.stderr,
                )
        self.assertFalse(os.path.exists(os.path.join(workspace, ".ai")))

    def test_session_store_path_overflow_is_clean_error(self):
        # HOME and the workspace slug can each approach the path
        # buffer's size, so the joined store path can overflow: the run
        # ends with the fit error before anything is written, never a
        # truncated path.
        workspace = self.make_workspace({})
        result = subprocess.run(
            [EXECUTABLE, "-C", workspace, "-S", "work", "-exec", "hi"],
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            env={"PATH": os.environ["PATH"], "HOME": "h" * 380},
            timeout=10,
        )
        self.assertEqual(result.returncode, 2)
        self.assertIn("does not fit", result.stderr)
        self.assertFalse(os.path.exists(os.path.join(workspace, ".ai")))

    def test_legacy_workspace_sessions_stay_reachable_through_resume(self):
        # Sessions saved by the old <workspace>/.ai layout are not
        # migrated: --list and --prune do not see them, the prune can
        # never delete them, and --resume still reads them by explicit
        # path.
        workspace = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, workspace, ignore_errors=True)
        legacy = os.path.join(workspace, ".ai")
        os.makedirs(legacy)
        legacy_file = os.path.join(legacy, "old.jsonl")
        with open(legacy_file, "w", encoding="utf-8") as handle:
            handle.write(
                '{"role":"user","content":"past"}\n'
                '{"role":"assistant","content":"earlier"}\n'
            )
        os.utime(legacy_file, (1, 1))
        listing = self.run_session_verb(["--list"], workspace)
        self.assertEqual(listing.returncode, 0)
        self.assertIn(
            f"[session] no sessions in {self.session_store(workspace)}",
            listing.stdout,
        )
        pruned = self.run_session_verb(["--prune", "30d"], workspace)
        self.assertEqual(pruned.returncode, 0)
        self.assertTrue(os.path.exists(legacy_file))
        result, endpoint = self.run_agent(
            [text_response("ok")],
            "next\n\n/exit\n\n",
            cwd=workspace,
            flags=("--resume", ".ai/old.jsonl"),
        )
        self.assertIn("[session] resumed 2 messages from .ai/old.jsonl", result.stdout)

    def test_session_flag_before_workspace_still_binds_store(self):
        # Flags parse in argv order, so -S can precede -C; the target
        # binds after the workspace is entered, and the banner proves it
        # resolved the store for -C's workspace rather than the launch
        # cwd.
        workspace = self.make_workspace({})
        result = subprocess.run(
            [EXECUTABLE, "-S", "work", "-C", workspace],
            input="/exit\n",
            capture_output=True,
            text=True,
            env={"PATH": os.environ["PATH"], "HOME": self.scratch_home()},
            timeout=10,
        )
        self.assertEqual(result.returncode, 0)
        self.assertIn(
            f"Session: {self.session_store(workspace)}/work.jsonl", result.stdout
        )

    def test_resume_missing_file_is_usage_error(self):
        with tempfile.TemporaryDirectory() as workspace:
            process = subprocess.run(
                [EXECUTABLE, "--resume", "absent.jsonl", "-exec", "hi"],
                input="",
                text=True,
                capture_output=True,
                timeout=5,
                env={"AI_API_URL": "http://127.0.0.1:9/v1", "PATH": os.environ["PATH"]},
                cwd=workspace,
            )
        self.assertEqual(process.returncode, 2)
        self.assertIn("cannot read session absent.jsonl", process.stdout + process.stderr)

    def test_continue_and_resume_conflict_is_usage_error(self):
        process = subprocess.run(
            [EXECUTABLE, "--continue", "--resume", "x.jsonl"],
            input="",
            text=True,
            capture_output=True,
            timeout=5,
            env={"AI_API_URL": "http://127.0.0.1:9/v1", "PATH": os.environ["PATH"]},
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("excludes", process.stderr)

    def test_session_and_resume_conflict_is_usage_error(self):
        for arguments in (
            ["-S", "work", "--resume", "x.jsonl"],
            ["--resume", "x.jsonl", "-S", "work"],
        ):
            with self.subTest(arguments=arguments):
                process = subprocess.run(
                    [EXECUTABLE] + arguments,
                    input="",
                    text=True,
                    capture_output=True,
                    timeout=5,
                    env={"AI_API_URL": "http://127.0.0.1:9/v1", "PATH": os.environ["PATH"]},
                )
                self.assertEqual(process.returncode, 2)
                self.assertIn("excludes", process.stderr)

    def test_bad_session_name_is_usage_error(self):
        with tempfile.TemporaryDirectory() as workspace:
            for name in ("../evil", "/tmp/evil", "a/b", ".", "..", "x" * 129):
                with self.subTest(name=name):
                    process = subprocess.run(
                        [EXECUTABLE, "-S", name, "-exec", "hi"],
                        input="",
                        text=True,
                        capture_output=True,
                        timeout=5,
                        env={"AI_API_URL": "http://127.0.0.1:9/v1", "PATH": os.environ["PATH"]},
                        cwd=workspace,
                    )
                    self.assertEqual(process.returncode, 2)
                    self.assertIn(
                        "session name must be a plain filename", process.stderr
                    )
                    self.assertFalse(os.path.exists(os.path.join(workspace, ".ai")))

    def test_session_flag_requires_a_name(self):
        process = subprocess.run(
            [EXECUTABLE, "-S"],
            input="",
            text=True,
            capture_output=True,
            timeout=5,
            env={"AI_API_URL": "http://127.0.0.1:9/v1", "PATH": os.environ["PATH"]},
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("requires a session name", process.stderr)

    def test_new_restarts_the_session_transcript(self):
        endpoint = Endpoint([text_response("first reply"), text_response("second reply")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE, "-S", "session"],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            cwd=workspace.name,
            env={
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "8",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "NO_COLOR": "1",
                "PATH": os.environ["PATH"],
                "HOME": self.scratch_home(),
            },
        )
        os.close(slave)

        register_pty_cleanup(self, process, master)

        read_until(master, b"[You]: ", 10)
        os.write(master, b"hello\r")
        read_until(master, b"first reply", 10)
        read_until(master, b"[You]: ", 10)
        os.write(master, b"/new\r")
        read_until(master, b"[context reset]", 5)
        read_until(master, b"[You]: ", 10)
        os.write(master, b"after\r")
        read_until(master, b"second reply", 10)
        read_until(master, b"[You]: ", 10)
        os.write(master, b"/exit\r")
        read_until(master, b"[bye]", 5)
        lines = self.read_session(workspace.name)
        self.assertEqual([line["role"] for line in lines], ["user", "assistant"])
        self.assertEqual(lines[0]["content"], "after")
        self.assertEqual(lines[1]["content"], "second reply")

    def test_tui_continue_flag_is_forwarded(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI resume forwarding")
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        os.makedirs(self.session_store(workspace.name))
        with open(
            os.path.join(self.session_store(workspace.name), "session.jsonl"), "w", encoding="utf-8"
        ) as handle:
            handle.write('{"role":"user","content":"saved question"}\n')
        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-continue-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "5",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
                "HOME": self.scratch_home(),
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-c", workspace.name, "-n", server, TUI_EXECUTABLE, "tui", "--continue",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(
            quiet_tmux_kill_session, server
        )
        deadline = time.monotonic() + 8
        output = ""
        while time.monotonic() < deadline:
            output = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout
            if "resumed 1 messages" in output:
                break
            time.sleep(0.2)
        self.assertIn(
            f"resumed 1 messages from {self.session_store(workspace.name)}/session.jsonl",
            output,
        )

    def test_tui_session_flag_is_forwarded(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI session forwarding")
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        os.makedirs(self.session_store(workspace.name))
        with open(
            os.path.join(self.session_store(workspace.name), "work.jsonl"), "w", encoding="utf-8"
        ) as handle:
            handle.write('{"role":"user","content":"saved question"}\n')
        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-session-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "5",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
                "HOME": self.scratch_home(),
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-c", workspace.name, "-n", server, TUI_EXECUTABLE, "tui",
                "-S", "work", "--continue",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        deadline = time.monotonic() + 8
        output = ""
        while time.monotonic() < deadline:
            output = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout
            if "resumed 1 messages" in output:
                break
            time.sleep(0.2)
        self.assertIn(
            f"resumed 1 messages from {self.session_store(workspace.name)}/work.jsonl",
            output,
        )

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

    def test_read_file_control_bytes_print_visible(self):
        workspace = self.make_workspace({"blob.txt": "x\x1b(0y\n"})
        result, endpoint = self.run_agent(
            [named_tool_response("read_file", {"path": "blob.txt"}), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("1\tx\\x1b(0y", result.stdout)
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
                                "name": "apply_patch",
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
            "Error: the apply_patch call exceeded the 82944 byte "
            "streamed-argument limit and its arguments were discarded, "
            "so nothing ran. Land the change as smaller patches, one file "
            "per apply_patch call, and read only the range you need.",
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

    def test_waiting_heartbeat_shows_then_yields_to_content(self):
        # The reasoning phase emits deltas the scanner discards, so the
        # wait before the first content byte can run tens of seconds; the
        # heartbeat names it. A delayed first response exercises the
        # window between the request notice and the stream header.
        result, endpoint = self.run_agent(
            [SlowResponse(["late\n"], interval=4.5), text_response("done")],
            "go\n\n/exit\n\n",
            extra_env={"AI_TIMEOUT_SECONDS": "10"},
            timeout=30,
        )
        self.assertRegex(result.stdout, r"\[waiting for the model\.\.\. \d+s\]")
        self.assertIn("late", result.stdout)
        self.assertEqual(len(endpoint.requests), 1)

    def test_waiting_heartbeat_erased_after_content(self):
        # Once content streams, the heartbeat must be gone: no stale
        # counter line survives next to the response text.
        result, endpoint = self.run_agent(
            [SlowResponse(["quick\n"], interval=4.5), text_response("done")],
            "go\n\n/exit\n\n",
            extra_env={"AI_TIMEOUT_SECONDS": "10"},
            timeout=30,
        )
        self.assertIn("quick", result.stdout)
        self.assertEqual(len(endpoint.requests), 1)

    def test_waiting_heartbeat_is_silent_under_ui_mode(self):
        # The TUI draws its own working counter in the pane border; the
        # backend must not interleave plain-terminal heartbeat lines into
        # the pipe the TUI renders from.
        result, endpoint = self.run_agent(
            [SlowResponse(["late\n"], interval=4.5), text_response("done")],
            "go\n\n/exit\n\n",
            flags=["--ui"],
            extra_env={"AI_TIMEOUT_SECONDS": "10"},
            timeout=30,
        )
        self.assertNotIn("waiting for the model", result.stdout)
        self.assertIn("late", result.stdout)
        self.assertEqual(len(endpoint.requests), 1)

    def test_ai_stream_zero_sends_no_stream_flag(self):
        result, endpoint = self.run_agent(
            [text_response("plain")],
            "go\n\n/exit\n\n",
            extra_env={"AI_STREAM": "0"},
        )
        self.assertNotIn("stream", endpoint.requests[0])
        self.assertEqual(result.stdout.count("[AI Response]:"), 1)
        self.assertIn("plain", result.stdout)

    def test_tui_working_border_counts_the_wait(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI streaming output")
        endpoint = Endpoint([SlowResponse(["late\n"], interval=3.0), text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-wait-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "10",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(
            quiet_tmux_kill_session, server
        )
        time.sleep(0.3)
        subprocess.run(
            ["tmux", "send-keys", "-t", server, "wait", "Enter"], check=True, timeout=5
        )
        # The border flips to the working status right away, then counts
        # the silent reasoning wait without any keypress.
        deadline = time.monotonic() + 8
        output = ""
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "AI is working (2s)" in output:
                break
            time.sleep(0.2)
        self.assertIn("AI is working (2s)", output)

    def test_tui_reconnect_border_names_a_down_network(self):
        # While the endpoint is down the border's wait is a reconnect, not
        # the model working, and the wording returns once the retries
        # exhaust and the request ends.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI reconnect status")
        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
        probe.close()
        server = f"ai-tui-reconnect-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{port}/v1",
                "AI_TIMEOUT_SECONDS": "10",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-s", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.3)
        subprocess.run(
            ["tmux", "send-keys", "-t", server, "hello", "Enter"], check=True, timeout=5
        )
        deadline = time.monotonic() + 8
        output = ""
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "[reconnecting in 1s (attempt 2/5)]" in output:
                break
            time.sleep(0.2)
        # The notice drives the border: once the pane shows the reconnect
        # notice, the border names the wait a reconnect, not the model.
        self.assertIn("[reconnecting in 1s (attempt 2/5)]", output)
        self.assertIn("AI is reconnecting", output)
        self.assertNotIn("AI is working", output)
        # The retries exhaust, [AI request inactive] lands, and the border
        # drops the reconnect naming with it.
        deadline = time.monotonic() + 30
        cleared = ""
        while time.monotonic() < deadline:
            cleared = self.capture_tui(server)
            if "AI is reconnecting" not in cleared:
                break
            time.sleep(0.2)
        self.assertNotIn("AI is reconnecting", cleared)
        self.assertIn("error: connect", cleared)

    def test_tui_jobs_border_counts_while_idle(self):
        # The [jobs] line names the elapsed only as of its printing, and
        # the backend prints it on events alone; the border keeps counting
        # on its own so "longest 0s" does not sit frozen while a job runs.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the TUI jobs border")
        endpoint = Endpoint([tool_response("sleep 6", name="start_job"), text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-jobs-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "5",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui", "--full-access",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.3)
        subprocess.run(["tmux", "send-keys", "-t", server, "go", "Enter"], check=True, timeout=5)
        deadline = time.monotonic() + 10
        output = ""
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "longest 3s" in output:
                break
            time.sleep(0.2)
        self.assertIn("1 running", output, f"jobs border never showed the job:\n{output}")
        self.assertIn("longest 3s", output, f"jobs border did not count up:\n{output}")
        self.assertNotIn("ss)", output, f"jobs border double-prints the seconds:\n{output}")
        # The job ends and the border drops the status again.
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "1 running" not in output and "[job 1 exited]" in output:
                break
            time.sleep(0.2)
        self.assertNotIn("1 running", output, f"jobs border did not clear:\n{output}")
        subprocess.run(["tmux", "send-keys", "-t", server, "F1"], check=True, timeout=5)

    def test_tui_esc_interrupts_request_and_keeps_session(self):
        # ESC is the interrupt gesture while the agent is busy: the TUI
        # forwards the byte to the backend, the request unwinds with
        # [request interrupted], and the session survives — the next
        # submit gets its answer.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the TUI ESC interrupt")
        endpoint = Endpoint([text_response("done"), text_response("after")], delay=3)
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-esc-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "8",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.3)
        subprocess.run(["tmux", "send-keys", "-t", server, "hi", "Enter"], check=True, timeout=5)
        time.sleep(1)  # the request is in flight against the 3s delay
        subprocess.run(["tmux", "send-keys", "-t", server, "Escape"], check=True, timeout=5)
        deadline = time.monotonic() + 10
        output = ""
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "[request interrupted]" in output:
                break
            time.sleep(0.2)
        self.assertIn("[request interrupted]", output, f"ESC did not interrupt the request:\n{output}")
        subprocess.run(["tmux", "send-keys", "-t", server, "again", "Enter"], check=True, timeout=5)
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "after" in output:
                break
            time.sleep(0.2)
        self.assertIn("after", output, f"session did not survive the interrupt:\n{output}")
        subprocess.run(["tmux", "send-keys", "-t", server, "F1"], check=True, timeout=5)

    def test_tui_renders_streamed_text(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI streaming output")
        endpoint = Endpoint([sse_response(deltas=["counting", " to ", "ten"])])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-stream-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(
            quiet_tmux_kill_session, server
        )
        # Keys injected before the TUI takes over the tty can be dropped.
        time.sleep(0.3)
        subprocess.run(
            ["tmux", "send-keys", "-t", server, "count", "Enter"], check=True, timeout=5
        )
        deadline = time.monotonic() + 8
        output = ""
        while time.monotonic() < deadline:
            output = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout
            if "counting to ten" in output:
                break
            time.sleep(0.2)
        self.assertIn("counting to ten", output)

    def capture_tui(self, server):
        return subprocess.run(
            ["tmux", "capture-pane", "-p", "-t", server],
            check=True,
            capture_output=True,
            text=True,
            timeout=5,
        ).stdout

    def test_tui_focus_scrolls_pane_to_bottom(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI pane focus")
        lines = "\n".join(f"scroll-line-{i}" for i in range(1, 41))
        endpoint = Endpoint(
            [sse_response(deltas=[lines]), sse_response(deltas=["pushed-after-scroll"])]
        )
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-focus-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(
            quiet_tmux_kill_session, server
        )
        # Keys injected before the TUI takes over the tty can be dropped.
        time.sleep(0.3)
        subprocess.run(
            ["tmux", "send-keys", "-t", server, "go", "Enter"], check=True, timeout=5
        )
        deadline = time.monotonic() + 8
        output = ""
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "scroll-line-40" in output:
                break
            time.sleep(0.2)
        self.assertIn("scroll-line-40", output)

        def wait_for(predicate, timeout=4):
            end = time.monotonic() + timeout
            captured = self.capture_tui(server)
            while time.monotonic() < end:
                if predicate(captured):
                    return captured
                time.sleep(0.2)
                captured = self.capture_tui(server)
            return captured

        def press(key):
            subprocess.run(
                ["tmux", "send-keys", "-t", server, key], check=True, timeout=5
            )

        # PageUp leaves the bottom of pane 1 behind.
        press("PageUp")
        output = wait_for(lambda text: "scroll-line-40" not in text)
        self.assertNotIn("scroll-line-40", output)

        # New content pushed to the pane snaps the view back to the bottom
        # without any pane switch.
        subprocess.run(
            ["tmux", "send-keys", "-t", server, "more", "Enter"], check=True, timeout=5
        )
        output = wait_for(lambda text: "pushed-after-scroll" in text)
        self.assertIn("pushed-after-scroll", output)

        # Tab moves the [*] focus to pane 2, and back to pane 1, whose view
        # must have snapped to the bottom again.
        press("PageUp")
        output = wait_for(lambda text: "pushed-after-scroll" not in text)
        self.assertNotIn("pushed-after-scroll", output)
        press("Tab")
        output = wait_for(lambda text: "AI Command Status [*]" in text)
        self.assertIn("AI Command Status [*]", output)
        press("Tab")
        output = wait_for(lambda text: "pushed-after-scroll" in text)
        self.assertIn("pushed-after-scroll", output)

    def test_tui_streaming_keeps_rendering_after_pane_switch(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI streaming output")
        endpoint = Endpoint([SlowResponse([f"trickle-line-{i}\n" for i in range(1, 51)])])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-trickle-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "10",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(
            quiet_tmux_kill_session, server
        )
        # Keys injected before the TUI takes over the tty can be dropped.
        time.sleep(0.3)
        subprocess.run(
            ["tmux", "send-keys", "-t", server, "go", "Enter"], check=True, timeout=5
        )
        # Wait until the stream is underway, then switch panes twice; the
        # input window is recreated by every layout redraw.
        deadline = time.monotonic() + 8
        output = ""
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "trickle-line-5" in output:
                break
            time.sleep(0.2)
        self.assertIn("trickle-line-5", output)
        subprocess.run(["tmux", "send-keys", "-t", server, "Tab"], check=True, timeout=5)
        subprocess.run(["tmux", "send-keys", "-t", server, "Tab"], check=True, timeout=5)
        # With no further keys the pane must keep following the stream; a
        # blocking wgetch after the redraw would freeze it partway.
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "trickle-line-50" in output:
                break
            time.sleep(0.2)
        self.assertIn("trickle-line-50", output)

    def test_tui_paints_streamed_partial_line(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI streaming output")
        # Deltas trickle in without newlines; only the last one ends the line.
        endpoint = Endpoint(
            [
                SlowResponse(
                    ["mid-line-alpha ", "mid-line-beta ", "mid-line-gamma", " done\n"],
                    interval=0.4,
                )
            ]
        )
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-partial-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "10",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(
            quiet_tmux_kill_session, server
        )
        # Keys injected before the TUI takes over the tty can be dropped.
        time.sleep(0.3)
        subprocess.run(
            ["tmux", "send-keys", "-t", server, "go", "Enter"], check=True, timeout=5
        )
        # The growing line must appear before its newline arrives; holding it
        # back until a quiet second passes would leave the pane empty here.
        deadline = time.monotonic() + 10
        output = ""
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "mid-line-alpha mid-line-beta" in output and "done" not in output:
                break
            time.sleep(0.1)
        self.assertIn("mid-line-alpha mid-line-beta", output)
        self.assertNotIn("done", output)
        # The finished line replaces its paint instead of duplicating it.
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "mid-line-gamma done" in output:
                break
            time.sleep(0.2)
        self.assertIn("mid-line-alpha mid-line-beta mid-line-gamma done", output)
        self.assertEqual(output.count("mid-line-alpha"), 1)

    def test_tui_steering_echo_appears_during_stream_silence(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI steering echo")
        # The reply fills the pane, then the stream holds silent for a
        # long gap; submitting a steering line inside that lull must echo
        # [You]: into the thoughts pane at once, because no further agent
        # output will arrive to repaint it.
        endpoint = Endpoint(
            [
                SlowResponse(
                    [f"quiet-line-{i}\n" for i in range(1, 31)]
                    + [("tail-after-silence\n", 8)],
                    interval=0.05,
                )
            ]
        )
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-steer-silence-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = os.environ.copy()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "30",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-n", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        # Keys injected before the TUI takes over the tty can be dropped.
        time.sleep(0.3)
        subprocess.run(
            ["tmux", "send-keys", "-t", server, "go", "Enter"], check=True, timeout=5
        )
        deadline = time.monotonic() + 10
        output = ""
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "quiet-line-30" in output:
                break
            time.sleep(0.2)
        self.assertIn("quiet-line-30", output)
        # The eight-second silence has begun; submit a steering direction
        # well inside it. The echo window must stay within the gap, so a
        # regression cannot pass by waiting for the tail to repaint.
        subprocess.run(
            ["tmux", "send-keys", "-t", server, "use smaller functions", "Enter"],
            check=True,
            timeout=5,
        )
        deadline = time.monotonic() + 4
        output = ""
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "[You]:" in output:
                break
            time.sleep(0.2)
        self.assertIn(
            "[You]:", output, f"steering echo missing during silent stream:\n{output}"
        )
        self.assertIn("use smaller functions", output)
        self.assertNotIn("tail-after-silence", output)
        # Once the gap ends the stream continues below the echoed line.
        deadline = time.monotonic() + 14
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "tail-after-silence" in output:
                break
            time.sleep(0.2)
        self.assertIn("tail-after-silence", output)
        self.assertLess(
            output.index("use smaller functions"),
            output.index("tail-after-silence"),
            f"steering echo below the resumed stream:\n{output}",
        )
        # The request ends with the tail: the backend's queue acknowledgment
        # would have printed by now, and it must not reach either pane — the
        # [You] echo above is the TUI's record of the same submission.
        time.sleep(1.0)
        output = self.capture_tui(server)
        self.assertNotIn("[live steering queued", output)

    def landlock_ready(self, result):
        if "landlock rules + lexical path filter" not in result.stdout:
            self.skipTest("kernel has no Landlock support")
        return result

    def scoped_home(self):
        # A writable directory outside any workspace AND outside /tmp (the
        # landlock ruleset deliberately keeps /tmp writable as scratch), so
        # writes there must be denied; $HOME is explicit because run_agent
        # settings do not carry it by default.
        home = tempfile.mkdtemp(prefix=".ai-landlock-", dir=os.path.expanduser("~"))
        self.addCleanup(shutil.rmtree, home, True)
        return home, {"HOME": home}

    def test_landlock_blocks_writes_outside_workspace(self):
        workspace = self.make_workspace({"keep.txt": "data\n"})
        home, env = self.scoped_home()
        # The path is spelled through $HOME so the lexical filter passes it;
        # only the OS-level rules can stop the write.
        result, _ = self.run_agent(
            [tool_response('echo x > $HOME/probe; printf RC_%s\\n "$?"'),
             text_response("done")],
            "go\n\na\n/exit\n\n",
            workspace=workspace,
            extra_env=env,
        )
        self.landlock_ready(result)
        self.assertIn("Permission denied", result.stdout)
        self.assertFalse(os.path.exists(os.path.join(home, "probe")))

    def test_landlock_keeps_workspace_writable(self):
        workspace = self.make_workspace({"src.txt": "one\n"})
        home, env = self.scoped_home()
        result, _ = self.run_agent(
            [tool_response("printf works > src.txt; cat src.txt"), text_response("done")],
            "go\n\na\n/exit\n\n",
            workspace=workspace,
            extra_env=env,
        )
        self.landlock_ready(result)
        self.assertIn("works", result.stdout)
        with open(os.path.join(workspace, "src.txt")) as handle:
            self.assertEqual(handle.read(), "works")

    def test_landlock_allows_tmp_scratch(self):
        workspace = self.make_workspace({})
        result, _ = self.run_agent(
            [tool_response('T=$(mktemp) && printf made > "$T" && rm -f "$T" && echo TMP-OK'),
             text_response("done")],
            "go\n\na\n/exit\n\n",
            workspace=workspace,
        )
        self.landlock_ready(result)
        self.assertIn("TMP-OK", result.stdout)

    def test_ai_landlock_zero_disables_enforcement(self):
        workspace = self.make_workspace({})
        home, env = self.scoped_home()
        env["AI_LANDLOCK"] = "0"
        result, _ = self.run_agent(
            [tool_response('printf x > $HOME/probe && echo OPT-OUT-WROTE'),
             text_response("done")],
            "go\n\na\n/exit\n\n",
            workspace=workspace,
            extra_env=env,
        )
        self.assertIn("Sandbox: lexical path filter (landlock disabled)", result.stdout)
        self.assertIn("OPT-OUT-WROTE", result.stdout)
        self.assertNotIn("Permission denied", result.stdout)
        self.assertTrue(os.path.exists(os.path.join(home, "probe")))

    def test_unscoped_runs_have_no_sandbox_banner(self):
        result, _ = self.run_agent(
            [tool_response("echo plain"), text_response("done")],
            "go\n\na\n/exit\n\n",
        )
        self.assertIn("unrestricted", result.stdout)
        self.assertNotIn("Sandbox:", result.stdout)

    def system_prompt_text(self, request):
        # Durable memory rides alongside the read ledger as its own
        # system message, so join every system message in the request.
        return "\n".join(
            message.get("content") or ""
            for message in request["messages"]
            if message["role"] == "system"
        )

    def memory_store(self, workspace):
        return os.path.join(self.session_store(workspace), "memory")

    def memory_save_response(self):
        return named_tool_response(
            "memory",
            {
                "action": "save",
                "name": "deploy-gate",
                "description": "How deploys are gated",
                "content": "Deploys require a green build before the tag is pushed.",
            },
        )

    def test_memory_tool_saves_a_durable_fact(self):
        workspace = self.make_workspace({})
        # The session store keys on the process cwd, so run the agent
        # from the workspace itself, like the session tests do.
        result, endpoint = self.run_agent(
            [self.memory_save_response(), text_response("saved it")],
            "remember the deploy gate\n\n\n/exit\n\n",
            workspace=workspace,
            cwd=workspace,
        )
        self.assertIn("[memory] saved deploy-gate", result.stdout)
        replies = self.tool_replies(endpoint)
        self.assertIn("saved deploy-gate", replies[0]["content"])
        store = self.memory_store(workspace)
        with open(os.path.join(store, "deploy-gate.md")) as handle:
            self.assertIn("Deploys require a green build", handle.read())
        with open(os.path.join(store, "MEMORY.md")) as handle:
            index = handle.read()
        self.assertIn("[deploy-gate](deploy-gate.md)", index)
        self.assertIn("How deploys are gated", index)

    def test_memory_tool_rejects_a_name_that_is_not_kebab_case(self):
        _, endpoint = self.run_agent(
            [
                named_tool_response(
                    "memory",
                    {
                        "action": "save",
                        "name": "Deploy Gate",
                        "description": "How deploys are gated",
                        "content": "Deploys require a green build.",
                    },
                ),
                text_response("noted"),
            ],
            "save that\n\n\n/exit\n\n",
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "Error: memory names are at most 64 lowercase letters, "
            "digits, and single hyphens.",
            replies[0]["content"],
        )

    def test_memory_tool_rejects_an_unknown_action(self):
        _, endpoint = self.run_agent(
            [
                named_tool_response(
                    "memory", {"action": "rename", "name": "deploy-gate"}
                ),
                text_response("noted"),
            ],
            "rename that\n\n\n/exit\n\n",
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "Error: unknown memory action rename; use save or delete.",
            replies[0]["content"],
        )

    def test_memory_tool_rejects_a_description_over_the_cap(self):
        _, endpoint = self.run_agent(
            [
                named_tool_response(
                    "memory",
                    {
                        "action": "save",
                        "name": "deploy-gate",
                        "description": "d" * 513,
                        "content": "Deploys require a green build.",
                    },
                ),
                text_response("noted"),
            ],
            "save that\n\n\n/exit\n\n",
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "Error: the memory description exceeds 512 characters.",
            replies[0]["content"],
        )

    def test_memory_tool_rejects_content_over_the_cap(self):
        _, endpoint = self.run_agent(
            [
                named_tool_response(
                    "memory",
                    {
                        "action": "save",
                        "name": "deploy-gate",
                        "description": "How deploys are gated",
                        "content": "x" * 8193,
                    },
                ),
                text_response("noted"),
            ],
            "save that\n\n\n/exit\n\n",
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "Error: the memory content exceeds 8192 characters.",
            replies[0]["content"],
        )

    def test_memory_tool_rejects_a_save_when_the_store_is_full(self):
        workspace = self.make_workspace({})
        # Seed the store to its cap on disk, the state a long-lived
        # workspace reaches across runs. Driving 128 scripted saves
        # instead would fold the model's window long before the cap and
        # eat scripted responses; this also exercises the load path that
        # counts memories already on disk.
        store = self.memory_store(workspace)
        os.makedirs(store, exist_ok=True)
        for number in range(1, 129):
            with open(
                os.path.join(store, "memo-%d.md" % number), "w"
            ) as handle:
                handle.write(
                    "---\ndescription: Fact %d\n---\n\n"
                    "Memory number %d.\n" % (number, number)
                )
        responses = [
            named_tool_response(
                "memory",
                {
                    "action": "save",
                    "name": "one-too-many",
                    "description": "One past the cap",
                    "content": "This memory should not land.",
                },
            )
        ]
        # A name already in the store can still be overwritten at the cap.
        responses.append(
            named_tool_response(
                "memory",
                {
                    "action": "save",
                    "name": "memo-1",
                    "description": "Fact 1 refreshed",
                    "content": "Overwriting a full store still works.",
                },
            )
        )
        responses.append(text_response("done"))
        _, endpoint = self.run_agent(
            responses,
            "save past the cap\n\n\n/exit\n\n",
            tool_rounds="4",
            workspace=workspace,
            cwd=workspace,
        )
        self.assertEqual(len(endpoint.requests), 3)
        # Each request carries only a recent window of the conversation,
        # so scan the tool replies across all of them.
        replies = [
            message["content"]
            for request in endpoint.requests
            for message in request["messages"]
            if message["role"] == "tool"
        ]
        self.assertIn("saved memo-1", replies)
        self.assertIn(
            "Error: the memory store already holds 128 memories; "
            "delete one first.",
            replies,
        )
        self.assertFalse(
            os.path.exists(os.path.join(store, "one-too-many.md"))
        )
        names = sorted(
            name
            for name in os.listdir(store)
            if name.endswith(".md") and name != "MEMORY.md"
        )
        self.assertEqual(len(names), 128)
        self.assertIn("memo-1.md", names)
        self.assertIn("memo-128.md", names)
        self.assertIn("MEMORY.md", os.listdir(store))
        with open(os.path.join(store, "memo-1.md")) as handle:
            refreshed = handle.read()
        self.assertIn("Overwriting a full store still works.", refreshed)

    def test_memory_tool_deletes_a_saved_fact(self):
        workspace = self.make_workspace({})
        self.run_agent(
            [self.memory_save_response(), text_response("saved")],
            "remember\n\n\n/exit\n\n",
            workspace=workspace,
            cwd=workspace,
        )
        _, endpoint = self.run_agent(
            [
                named_tool_response(
                    "memory", {"action": "delete", "name": "deploy-gate"}
                ),
                text_response("dropped it"),
            ],
            "forget the gate\n\n\n/exit\n\n",
            workspace=workspace,
            cwd=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn("deleted deploy-gate", replies[0]["content"])
        store = self.memory_store(workspace)
        self.assertFalse(os.path.exists(os.path.join(store, "deploy-gate.md")))
        index_path = os.path.join(store, "MEMORY.md")
        if os.path.exists(index_path):
            with open(index_path) as handle:
                self.assertNotIn("deploy-gate", handle.read())

    def test_saved_memory_reaches_the_next_conversation(self):
        workspace = self.make_workspace({})
        self.run_agent(
            [self.memory_save_response(), text_response("saved")],
            "remember\n\n\n/exit\n\n",
            workspace=workspace,
            cwd=workspace,
        )
        _, endpoint = self.run_agent(
            [text_response("fresh start")],
            "fresh session\n\n/exit\n\n",
            workspace=workspace,
            cwd=workspace,
        )
        system_text = self.system_prompt_text(endpoint.requests[0])
        self.assertIn("Durable memory for this workspace lives in", system_text)
        self.assertIn("[deploy-gate](deploy-gate.md)", system_text)
        self.assertIn("How deploys are gated", system_text)

    def test_memory_listing_survives_the_new_command(self):
        workspace = self.make_workspace({})
        self.run_agent(
            [self.memory_save_response(), text_response("saved")],
            "remember\n\n\n/exit\n\n",
            workspace=workspace,
            cwd=workspace,
        )
        _, endpoint = self.run_agent(
            [text_response("first"), text_response("second")],
            "go\n\n/new\n\nagain\n\n/exit\n\n",
            workspace=workspace,
            cwd=workspace,
        )
        system_text = self.system_prompt_text(endpoint.requests[1])
        self.assertIn("[deploy-gate](deploy-gate.md)", system_text)

    def test_memory_command_reports_when_nothing_is_saved(self):
        result, _ = self.run_agent(
            [text_response("unused")],
            "/memory\n\n/exit\n\n",
        )
        self.assertIn("No memory saved for this workspace yet.", result.stdout)

    def test_memory_command_lists_saved_facts(self):
        workspace = self.make_workspace({})
        self.run_agent(
            [self.memory_save_response(), text_response("saved")],
            "remember\n\n\n/exit\n\n",
            workspace=workspace,
            cwd=workspace,
        )
        result, _ = self.run_agent(
            [text_response("unused")],
            "/memory\n\n/exit\n\n",
            workspace=workspace,
            cwd=workspace,
        )
        self.assertIn("deploy-gate", result.stdout)
        self.assertNotIn(
            "No memory saved for this workspace yet.", result.stdout
        )

    def test_read_file_reads_a_saved_memory_file(self):
        workspace = self.make_workspace({})
        self.run_agent(
            [self.memory_save_response(), text_response("saved")],
            "remember\n\n\n/exit\n\n",
            workspace=workspace,
            cwd=workspace,
        )
        fact_path = os.path.join(self.memory_store(workspace), "deploy-gate.md")
        _, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"path": fact_path}),
                text_response("read it"),
            ],
            "read the fact\n\n\n/exit\n\n",
            workspace=workspace,
            cwd=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn("Deploys require a green build", replies[0]["content"])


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
