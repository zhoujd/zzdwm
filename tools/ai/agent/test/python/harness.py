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


ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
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



class AgentHarness(unittest.TestCase):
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

    def pinned_ledger(self, request):
        for message in request["messages"]:
            if (
                message.get("role") == "system"
                and (message.get("content") or "").startswith("[read this session]")
            ):
                return message
        return None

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

    def pinned_summary(self, request):
        for message in request["messages"]:
            if (
                message.get("role") == "system"
                and "CONVERSATION SUMMARY" in (message.get("content") or "")
            ):
                return message
        return None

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

    def system_content(self, endpoint):
        return "".join(
            message.get("content", "")
            for message in endpoint.requests[0]["messages"]
            if message["role"] == "system"
        )

    def read_session(self, workspace, name="session.jsonl"):
        path = os.path.join(self.session_store(workspace), name)
        with open(path, encoding="utf-8") as handle:
            return [json.loads(line) for line in handle if line.strip()]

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

    def pinned_ledger(self, request):
        for message in request["messages"]:
            if (
                message.get("role") == "system"
                and (message.get("content") or "").startswith("[read this session]")
            ):
                return message
        return None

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

    def pinned_summary(self, request):
        for message in request["messages"]:
            if (
                message.get("role") == "system"
                and "CONVERSATION SUMMARY" in (message.get("content") or "")
            ):
                return message
        return None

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

    def system_content(self, endpoint):
        return "".join(
            message.get("content", "")
            for message in endpoint.requests[0]["messages"]
            if message["role"] == "system"
        )

    def read_session(self, workspace, name="session.jsonl"):
        path = os.path.join(self.session_store(workspace), name)
        with open(path, encoding="utf-8") as handle:
            return [json.loads(line) for line in handle if line.strip()]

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
