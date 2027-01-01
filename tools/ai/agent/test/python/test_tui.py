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
    AgentHarness, EXECUTABLE, TUI_EXECUTABLE, read_until,
    register_pty_cleanup, quiet_tmux_kill_session,
    quiet_tmux_kill_server, tool_response, named_tool_response,
    text_response, sse_response, task_state_response, ProgressTestRunner,
    Endpoint, SlowResponse
)

class TuiTests(AgentHarness):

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
        output += read_until(master, b"[AI is working (3s, round 1/128, patch 0)]", 10)
        os.write(master, b"use smaller functions")
        # The 6s repaint must put the counter back on its own row and
        # re-echo the input line below it, not overwrite the typed text.
        output += read_until(master, b"[AI is working (6s, round 1/128, patch 0)]", 10)
        # Content arrives when the 8s hold ends; it must reclaim the
        # heartbeat row before the response prints.
        output += read_until(master, b"[live steering queued]: use smaller functions", 15)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(
            b"\r\33[K[AI is working (3s, round 1/128, patch 0)] \r\r\nuse smaller functions", output
        )
        self.assertIn(
            b"[AI is working (6s, round 1/128, patch 0)] \r\33[1B\33[Kuse smaller functions", output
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
        output += read_until(master, b"[AI is working (3s, round 1/128, patch 0)]", 10)
        os.write(master, b"\r")
        output += read_until(master, b"[live steering queued]: use smaller functions", 10)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(
            b"\r\33[K[AI is working (3s, round 1/128, patch 0)] \r\r\nuse smaller functions", output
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
        output += read_until(master, b"[AI is working (3s, round 1/128, patch 0)]", 10)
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
        beat = output.find(b"[AI is working (6s, round 1/128, patch 0)]")
        self.assertGreater(beat, notice)
        self.assertIn(b"\r\33[1A\33[K[AI is working (6s, round 1/128, patch 0)]", output)
        # No row stacking: between the first heartbeat and the response
        # header, the only newlines are the first show's row reserve and
        # the header's own break, and the row is deleted exactly once.
        start = output.find(b"[AI is working (3s, round 1/128, patch 0)]")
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
        start = output.find(b"[AI is working (3s, round 1/128, patch 0)]")
        end = output.find(b"error: receive response")
        self.assertGreater(start, 0)
        self.assertGreater(end, start)
        window = output[start:end]
        self.assertEqual(window.count(b"\r\n"), 2)
        self.assertEqual(window.count(b"\33[M"), 1)
        self.assertGreaterEqual(window.count(b"[AI is working"), 3)
        self.assertGreaterEqual(window.count(b"[retrying"), 2)
        # The exit's single row delete sits right before the intact error
        # line, and the closing marker follows it with nothing interleaved.
        self.assertIn(b"\r\33[1A\33[M\r\nerror: receive response: Protocol error\r\n", output)
        self.assertIn(b"Protocol error\r\n[AI request inactive]", output)

    def _launch_tui_in_tmux(self, api_url, timeout_seconds):
        # A private tmux server keeps the TUI off any live server, and
        # remain-on-exit holds the last drawn frame after the TUI
        # leaves, so the exit notices stay capturable.
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        home = self.scratch_home()
        server_dir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, server_dir, ignore_errors=True)
        server_socket = os.path.join(server_dir, "tmux.sock")
        session = "tui-exit-%d" % os.getpid()
        subprocess.run(
            [
                "tmux",
                "-f",
                "/dev/null",
                "-S",
                server_socket,
                "new-session",
                "-d",
                "-s",
                session,
                "-x",
                "120",
                "-y",
                "30",
                "-c",
                workspace.name,
                "-n",
                "main",
                TUI_EXECUTABLE,
                "tui",
                "-C",
                workspace.name,
            ],
            env={
                "AI_API_URL": api_url,
                "AI_TIMEOUT_SECONDS": timeout_seconds,
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
                "HOME": home,
            },
            check=True,
            timeout=10,
        )
        self.addCleanup(
            subprocess.run,
            [
                "tmux",
                "-S",
                server_socket,
                "kill-server",
            ],
            check=False,
            timeout=10,
        )
        subprocess.run(
            [
                "tmux",
                "-S",
                server_socket,
                "set-option",
                "-w",
                "-t",
                session,
                "remain-on-exit",
                "on",
            ],
            check=True,
            timeout=10,
        )
        return server_socket, session, home

    def _tui_pane_pid(self, server_socket, session):
        result = subprocess.run(
            [
                "tmux",
                "-S",
                server_socket,
                "list-panes",
                "-t",
                session,
                "-F",
                "#{pane_pid}",
            ],
            capture_output=True,
            text=True,
            check=True,
            timeout=10,
        )
        return int(result.stdout.split()[0])

    def _tui_pane_dead(self, server_socket, session):
        # remain-on-exit keeps the pane (and its last frame) on screen
        # after the frontend leaves, so liveness is the pane's dead
        # flag, not the session's existence: a live frontend reads 0,
        # an exited one 1, and the last frame stays assertable either
        # way.
        result = subprocess.run(
            [
                "tmux",
                "-S",
                server_socket,
                "list-panes",
                "-t",
                session,
                "-F",
                "#{pane_dead}",
            ],
            capture_output=True,
            text=True,
            check=True,
            timeout=10,
        )
        return result.stdout.split()[0] == "1"

    def _capture_tui_pane(self, server_socket, session):
        # capture-pane hands back the drawn screen with the pane borders
        # in it; collapsing whitespace keeps a notice that wrapped, or
        # shares its line with a border, assertable as one phrase. The
        # history window matters once the pane is dead: tmux trades the
        # frame's top row for its "Pane is dead" banner on the last row
        # (a lone post-endwin line slides into history; a second line
        # would stay visible), so reaching back through history keeps
        # the exit notice assertable after the frontend has left.
        result = subprocess.run(
            [
                "tmux",
                "-S",
                server_socket,
                "capture-pane",
                "-p",
                "-S",
                "-50",
                "-t",
                session,
            ],
            capture_output=True,
            text=True,
            timeout=10,
        )
        return " ".join(result.stdout.split())

    def _single_leaf_descendant(self, root_pid):
        # The pane process is the TUI (or a thin wrapper around it) and
        # the backend is the child start_agent forked, so the one leaf
        # under the pane is the backend: nothing has handed it tool
        # children yet.
        children = {}
        for entry in os.listdir("/proc"):
            if not entry.isdigit():
                continue
            try:
                with open("/proc/" + entry + "/status", "r") as handle:
                    for line in handle:
                        if line.startswith("PPid:"):
                            children.setdefault(int(line.split()[1]), []).append(
                                int(entry)
                            )
                            break
            except OSError:
                continue
        leaves = []
        frontier = [root_pid]
        while frontier:
            parent = frontier.pop()
            for child in children.get(parent, []):
                frontier.append(child)
                if not children.get(child):
                    leaves.append(child)
        if len(leaves) != 1:
            return None
        return leaves[0]

    def test_tui_names_a_crashed_backend_in_the_commands_pane(self):
        # A backend dying on a signal is the mystery the poll loop
        # exists to decode: the pipe EOF must land as a notice naming
        # the signal, and the backend's own cause line must outlive the
        # terminal in ~/.ai/exit-causes.log. The endpoint accepts and
        # never answers, so the backend is alive and mid-request when
        # the signal lands, the shape the lost monitored run had.
        # A socket that listens but never accepts still completes the
        # backend's connect through the backlog, so the request is
        # written and the backend blocks on a reply that never comes —
        # alive and mid-request, the shape the lost run had.
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        self.addCleanup(listener.close)
        server_socket, session, home = self._launch_tui_in_tmux(
            "http://127.0.0.1:%d/v1" % listener.getsockname()[1], "30"
        )
        pane_pid = self._tui_pane_pid(server_socket, session)
        # A line of text, then the empty line after it, submits the
        # prompt — the same blank-line submit the plain REPL takes.
        subprocess.run(
            [
                "tmux",
                "-S",
                server_socket,
                "send-keys",
                "-t",
                session,
                "hello",
                "Enter",
                "Enter",
            ],
            check=True,
            timeout=10,
        )
        backend_pid = None
        deadline = time.time() + 15
        while time.time() < deadline:
            backend_pid = self._single_leaf_descendant(pane_pid)
            if backend_pid is not None:
                break
            time.sleep(0.2)
        self.assertIsNotNone(
            backend_pid, "no single backend child under the TUI pane"
        )
        os.kill(backend_pid, signal.SIGSEGV)
        notice = ""
        deadline = time.time() + 20
        while time.time() < deadline:
            notice = self._capture_tui_pane(server_socket, session)
            if "backend ended on signal 11" in notice:
                break
            time.sleep(0.05)
        self.assertIn(
            "[agent] backend ended on signal 11",
            notice,
            "crash notice not in the panes:\n" + notice,
        )
        # A crash is a mystery to read, not a session to bury: the
        # frontend outlives the crashed backend with its panes — and
        # the transcript around the notice — still on screen.
        self.assertFalse(
            self._tui_pane_dead(server_socket, session),
            "the frontend died with the crashed backend",
        )
        # The linger ends by gesture, not on its own: C-Q is the
        # one-press quit, and leaving is a plain clean shutdown.
        subprocess.run(
            [
                "tmux",
                "-S",
                server_socket,
                "send-keys",
                "-t",
                session,
                "C-q",
            ],
            check=True,
            timeout=10,
        )
        deadline = time.time() + 10
        while time.time() < deadline:
            if self._tui_pane_dead(server_socket, session):
                break
            time.sleep(0.1)
        self.assertTrue(
            self._tui_pane_dead(server_socket, session),
            "the frontend ignored C-Q after the backend crash",
        )
        with open(os.path.join(home, ".ai", "exit-causes.log"), "r") as handle:
            causes = handle.read()
        self.assertIn(
            "backend pid %d died on signal 11" % backend_pid,
            causes,
            "cause line not in the log:\n" + causes,
        )
        self.assertNotIn(
            "frontend pid", causes, "the TUI itself must leave no cause line:\n" + causes
        )

    def test_tui_names_the_code_when_the_backend_leaves_on_its_own(self):
        # A backend that leaves on its own is an exit, not a crash:
        # the frontend follows it out, and the decoded code lands as a
        # plain line once the screen comes down — remain-on-exit keeps
        # the pane's last frame, so the line outlives endwin and sits
        # above the returning shell prompt. /exit is the honest way to
        # make the backend leave: the REPL breaks on it and the
        # process ends with code 0, no signal — so the exit-causes log
        # stays silent, cause lines being for fatal signals only.
        # Bound but never listening: the port stays reserved for this
        # test and every connect to it is refused outright. The exit
        # path issues no request, so the endpoint is never reached; it
        # only keeps an accidental request fast to fail.
        dead_port = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        dead_port.bind(("127.0.0.1", 0))
        self.addCleanup(dead_port.close)
        server_socket, session, home = self._launch_tui_in_tmux(
            "http://127.0.0.1:%d/v1" % dead_port.getsockname()[1], "2"
        )
        time.sleep(1)
        # The same blank-line submit the plain REPL takes: a line of
        # text, then the empty line after it. The TUI forwards the
        # line to the backend's REPL, which breaks on /exit.
        subprocess.run(
            [
                "tmux",
                "-S",
                server_socket,
                "send-keys",
                "-t",
                session,
                "/exit",
                "Enter",
                "Enter",
            ],
            check=True,
            timeout=10,
        )
        # The frontend follows a clean exit out — the contrast with
        # the crash test, where the pane must stay.
        deadline = time.time() + 30
        while time.time() < deadline:
            if self._tui_pane_dead(server_socket, session):
                break
            time.sleep(0.1)
        self.assertTrue(
            self._tui_pane_dead(server_socket, session),
            "the frontend stayed up after the backend's clean exit",
        )
        notice = ""
        deadline = time.time() + 10
        while time.time() < deadline:
            notice = self._capture_tui_pane(server_socket, session)
            if "[agent] backend exited with code 0" in notice:
                break
            time.sleep(0.1)
        self.assertIn(
            "[agent] backend exited with code 0",
            notice,
            "exit-code line not in the pane's last frame:\n" + notice,
        )
        with open(os.path.join(home, ".ai", "exit-causes.log"), "r") as handle:
            causes = handle.read()
        self.assertNotIn(
            "died on signal", causes, "a clean exit writes no cause line:\n" + causes
        )

    def test_backend_heartbeat_advances_while_a_request_waits(self):
        # The heartbeat stamp is the SIGKILL-versus-crash discriminator:
        # a backend waiting on an endpoint that accepts and never
        # answers keeps touching ~/.ai/backend-heartbeat, so the
        # stamp's mtime advances while the request is in flight. The
        # prompt needs its terminating blank line — a lone "hi\n" never
        # submits, the run wraps up without ever issuing a request,
        # and no heartbeat would land.
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        self.addCleanup(listener.close)
        port = listener.getsockname()[1]
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        home = self.scratch_home()
        process = subprocess.Popen(
            [EXECUTABLE],
            stdin=subprocess.PIPE,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            cwd=workspace.name,
            env={
                "AI_API_URL": "http://127.0.0.1:%d/v1" % port,
                "AI_TIMEOUT_SECONDS": "30",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
                "HOME": home,
            },
        )

        def cleanup():
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()

        self.addCleanup(cleanup)
        try:
            process.stdin.write(b"hi\n\n")
            process.stdin.close()
        except OSError:
            self.fail("the agent closed its stdin before the prompt landed")
        heartbeat = os.path.join(home, ".ai", "backend-heartbeat")
        deadline = time.time() + 20
        while not os.path.exists(heartbeat) and time.time() < deadline:
            time.sleep(0.2)
        self.assertTrue(
            os.path.exists(heartbeat),
            "heartbeat file never created under " + home,
        )
        first = os.stat(heartbeat).st_mtime
        time.sleep(7)
        second = os.stat(heartbeat).st_mtime
        self.assertGreater(
            second, first, "heartbeat stamp did not advance while waiting"
        )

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
        output += read_until(master, b"[AI is reconnecting (3s, round 1/128, patch 0)]", 10)
        output += read_until(master, b"[AI request inactive]", 30)
        os.write(master, b"/exit\r")
        output += read_until(master, b"[bye]", 5)
        self.assertIn(b"[AI is reconnecting (3s, round 1/128, patch 0)]", output)
        self.assertNotIn(b"[AI is working", output)
        self.assertGreaterEqual(output.count(b"[reconnecting in"), 2)
        self.assertIn(b"error: connect", output)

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
            environment = self.child_env()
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
            environment = self.child_env()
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

    def test_tui_routes_grep_and_find_to_command_pane(self):
        # Search tools read like any other tool activity: the request
        # echo and the result rows (matched lines, found paths) belong
        # under the AI Command Status border, not in the thoughts pane.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI tool routing")
        with tempfile.TemporaryDirectory() as workspace:
            with open(os.path.join(workspace, "note.txt"), "w", encoding="utf-8") as handle:
                handle.write("needle line\n")
            endpoint = Endpoint(
                [
                    named_tool_response("grep", {"pattern": "needle"}),
                    named_tool_response("find_files", {"glob": "*.txt"}),
                    text_response("finished"),
                ]
            )
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-search-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = self.child_env()
            environment["AI_API_URL"] = f"http://127.0.0.1:{endpoint.port}/v1"
            environment["AI_TIMEOUT_SECONDS"] = "2"
            environment["AI_COMMAND_TIMEOUT_SECONDS"] = "2"
            subprocess.run(
                [
                    "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "120", "-y", "30",
                    "-n", server, TUI_EXECUTABLE, "tui", "-C", workspace,
                ],
                env=environment,
                check=True,
                timeout=5,
            )
            self.addCleanup(quiet_tmux_kill_session, server)
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "search"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 10
            output = ""
            while time.monotonic() < deadline:
                output = subprocess.run(
                    ["tmux", "capture-pane", "-p", "-t", server, "-S", "-"],
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=5,
                ).stdout
                if "finished" in output and "[AI finds files]" in output:
                    break
                time.sleep(0.2)
            thoughts, _, commands = output.partition("AI Command Status")
            self.assertIn("[AI greps]", commands, f"grep echo not in command pane:\n{output}")
            self.assertIn("note.txt:1:needle line", commands, f"match row not in command pane:\n{output}")
            self.assertIn("[AI finds files]", commands, f"find echo not in command pane:\n{output}")
            self.assertIn("note.txt", commands, f"find row not in command pane:\n{output}")
            self.assertNotIn("[AI greps]", thoughts)
            self.assertNotIn("needle line", thoughts)
            self.assertNotIn("[AI finds files]", thoughts)
            # C-Q is the one-press exit; F1 needs a pair now.
            subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)

    def test_tui_routes_engine_tagged_search_banners_to_command_pane(self):
        # AI_SEARCH_ENGINE=external tags the search echoes with the
        # engine in flight; the parenthesized suffix must not defeat the
        # pane router's prefix match, or the banners drift into thoughts.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI tool routing")
        with tempfile.TemporaryDirectory() as workspace:
            with open(os.path.join(workspace, "note.txt"), "w", encoding="utf-8") as handle:
                handle.write("needle line\n")
            endpoint = Endpoint(
                [
                    named_tool_response("grep", {"pattern": "needle"}),
                    named_tool_response("find_files", {"glob": "*.txt"}),
                    text_response("finished"),
                ]
            )
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-extsearch-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = self.child_env()
            environment["AI_API_URL"] = f"http://127.0.0.1:{endpoint.port}/v1"
            environment["AI_TIMEOUT_SECONDS"] = "2"
            environment["AI_COMMAND_TIMEOUT_SECONDS"] = "2"
            environment["AI_SEARCH_ENGINE"] = "external"
            subprocess.run(
                [
                    "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "120", "-y", "30",
                    "-n", server, TUI_EXECUTABLE, "tui", "-C", workspace,
                ],
                env=environment,
                check=True,
                timeout=5,
            )
            self.addCleanup(quiet_tmux_kill_session, server)
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "search"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 10
            output = ""
            while time.monotonic() < deadline:
                output = subprocess.run(
                    ["tmux", "capture-pane", "-p", "-t", server, "-S", "-"],
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=5,
                ).stdout
                if "finished" in output and "[AI finds files (fd)]" in output:
                    break
                time.sleep(0.2)
            thoughts, _, commands = output.partition("AI Command Status")
            self.assertIn("[AI greps (rg)]", commands, f"grep echo not in command pane:\n{output}")
            self.assertIn("note.txt:1:needle line", commands, f"match row not in command pane:\n{output}")
            self.assertIn("[AI finds files (fd)]", commands, f"find echo not in command pane:\n{output}")
            self.assertIn("note.txt", commands, f"find row not in command pane:\n{output}")
            self.assertNotIn("[AI greps (rg)]", thoughts)
            self.assertNotIn("needle line", thoughts)
            self.assertNotIn("[AI finds files (fd)]", thoughts)
            # C-Q is the one-press exit; F1 needs a pair now.
            subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)

    def test_tui_routes_multi_path_reads_to_command_pane(self):
        # The array form's echo names every file on one line and rides
        # the commands pane like the single-path read it extends; the
        # per-file section headers land there too, not in thoughts.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI tool routing")
        with tempfile.TemporaryDirectory() as workspace:
            for name, body in (("a.txt", "alpha\n"), ("b.txt", "beta\n")):
                with open(os.path.join(workspace, name), "w", encoding="utf-8") as handle:
                    handle.write(body)
            endpoint = Endpoint(
                [
                    named_tool_response("read_file", {"paths": ["a.txt", "b.txt"]}),
                    text_response("finished"),
                ]
            )
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-multipath-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = self.child_env()
            environment["AI_API_URL"] = f"http://127.0.0.1:{endpoint.port}/v1"
            environment["AI_TIMEOUT_SECONDS"] = "2"
            environment["AI_COMMAND_TIMEOUT_SECONDS"] = "2"
            subprocess.run(
                [
                    "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "120", "-y", "30",
                    "-n", server, TUI_EXECUTABLE, "tui", "-C", workspace,
                ],
                env=environment,
                check=True,
                timeout=5,
            )
            self.addCleanup(quiet_tmux_kill_session, server)
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "survey"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 10
            output = ""
            while time.monotonic() < deadline:
                output = subprocess.run(
                    ["tmux", "capture-pane", "-p", "-t", server, "-S", "-"],
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=5,
                ).stdout
                if "finished" in output and "[AI reads files]" in output:
                    break
                time.sleep(0.2)
            thoughts, _, commands = output.partition("AI Command Status")
            self.assertIn("[AI reads files]: a.txt, b.txt", commands, f"multi-path echo not in command pane:\n{output}")
            self.assertIn("[file read: a.txt, 1 line]", commands, f"section header not in command pane:\n{output}")
            # The pane renders the row's tab as spaces.
            self.assertRegex(commands, r"1\s+alpha")
            self.assertNotIn("[AI reads files]", thoughts)
            self.assertNotIn("alpha", thoughts)
            # C-Q is the one-press exit; F1 needs a pair now.
            subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)

    def test_tui_ctrl_q_quits_promptly_while_backend_writes_large_output(self):
        # The TUI drains the backend pipe one 1024-byte chunk per input
        # loop pass, so about 10 KiB/s, while tool bodies are written at
        # memory speed. One 64 KiB body mostly fits the pipe, but a
        # second big read starts writing while the pipe is still full of
        # the first, so its write stays blocked for many seconds. C-Q
        # used to park the TUI in a bare waitpid right then: with no
        # reader left, write_all retries EINTR forever and both processes
        # wedge. The exit now drains while waiting and SIGKILLs a backend
        # that outlives the deadline, so the session must end inside it.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI quit teardown")
        with tempfile.TemporaryDirectory() as workspace:
            for name, fill in (("big1.txt", "x"), ("big2.txt", "y")):
                with open(os.path.join(workspace, name), "w", encoding="utf-8") as handle:
                    handle.write((fill * 699 + "\n") * 200)
            endpoint = Endpoint(
                [
                    named_tool_response("read_file", {"path": "big1.txt"}),
                    named_tool_response("read_file", {"path": "big2.txt"}),
                    text_response("done"),
                ]
            )
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-ctrlq-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            # A wedged backend survives the tmux server teardown as an
            # orphan blocked in write(); only SIGKILL reaps it.
            def kill_stray_backend(workspace=workspace):
                if shutil.which("pkill") is not None:
                    subprocess.run(
                        ["pkill", "-9", "-f", f"--ui -C {workspace}"],
                        capture_output=True,
                    )
            self.addCleanup(kill_stray_backend)
            environment = self.child_env()
            environment["AI_API_URL"] = f"http://127.0.0.1:{endpoint.port}/v1"
            environment["AI_TIMEOUT_SECONDS"] = "2"
            environment["AI_COMMAND_TIMEOUT_SECONDS"] = "2"
            subprocess.run(
                [
                    "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                    "-s", server, TUI_EXECUTABLE, "tui", "-C", workspace,
                ],
                env=environment,
                check=True,
                timeout=5,
            )
            self.addCleanup(quiet_tmux_kill_session, server)
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "survey"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            # The second body's rows reaching the pane means its write is
            # underway against a pipe still carrying the first body, so
            # the backend is blocked in write() for the next many KiB.
            deadline = time.monotonic() + 25
            output = ""
            while time.monotonic() < deadline:
                output = subprocess.run(
                    ["tmux", "capture-pane", "-p", "-t", server, "-S", "-"],
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=5,
                ).stdout
                if "y" * 50 in output:
                    break
                time.sleep(0.2)
            self.assertIn("y" * 50, output, f"second body never reached the pane:\n{output}")
            subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)
            # The drain frees the pipe, the blocked write completes, the
            # backend unwinds, and the session dies well inside the
            # deadline the exit sequence enforces.
            quit_deadline = time.monotonic() + 10
            while time.monotonic() < quit_deadline:
                if (
                    subprocess.run(
                        ["tmux", "has-session", "-t", server],
                        capture_output=True,
                        timeout=5,
                    ).returncode
                    != 0
                ):
                    break
                time.sleep(0.2)
            alive = (
                subprocess.run(
                    ["tmux", "has-session", "-t", server],
                    capture_output=True,
                    timeout=5,
                ).returncode
                == 0
            )
            self.assertFalse(
                alive,
                "C-Q during a blocked large tool write left the TUI wedged "
                "(session still alive after the exit deadline)",
            )

    def test_tui_routes_wrapup_notices_to_thoughts_pane(self):
        # The round-budget ladder's banners are turn-level status: the
        # advisory nudges belong in the
        # conversation flow, not among the tool output the commands pane
        # collects. The ladder arithmetic with AI_TOOL_ROUNDS=9: the
        # gentle nudge at round 1 (an eighth), the firm nudge at round 2
        # (a quarter), and the final zero-edit warning at round 3
        # (three eighths) — each riding exactly one request while every
        # tool stays live, since the ladder never refuses a call; the
        # turn ends in text when the model answers.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI tool routing")
        with tempfile.TemporaryDirectory() as workspace:
            endpoint = Endpoint(
                [
                    named_tool_response("list_dir", {"path": "."}),
                    named_tool_response("list_dir", {"path": "."}),
                    named_tool_response("list_dir", {"path": "."}),
                    text_response("wrapped up"),
                ]
            )
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-wrapup-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = self.child_env()
            environment.update(
                {
                    "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                    "AI_TIMEOUT_SECONDS": "2",
                    "AI_COMMAND_TIMEOUT_SECONDS": "2",
                    "AI_TOOL_ROUNDS": "9",
                    "PATH": os.environ["PATH"],
                }
            )
            subprocess.run(
                [
                    "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "120", "-y", "30",
                    "-n", server, TUI_EXECUTABLE, "tui", "-C", workspace,
                ],
                env=environment,
                check=True,
                timeout=5,
            )
            self.addCleanup(quiet_tmux_kill_session, server)
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "wrap"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 10
            output = ""
            while time.monotonic() < deadline:
                output = subprocess.run(
                    ["tmux", "capture-pane", "-p", "-t", server, "-S", "-"],
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=5,
                ).stdout
                if "wrapped up" in output and "final zero-edit warning" in output:
                    break
                time.sleep(0.2)
            thoughts, _, commands = output.partition("AI Command Status")
            self.assertIn(
                "[auto-steer: gentle nudge sent after 1 rounds]", thoughts,
                f"gentle nudge not in thoughts pane:\n{output}",
            )
            self.assertIn(
                "[auto-steer: firm nudge sent after 2 rounds]", thoughts,
                f"firm nudge not in thoughts pane:\n{output}",
            )
            self.assertIn(
                "[auto-steer: final zero-edit warning sent after 3 rounds]", thoughts,
                f"final warning not in thoughts pane:\n{output}",
            )
            self.assertNotIn("refused", thoughts, f"a tool was refused:\n{output}")
            self.assertIn("wrapped up", thoughts, f"final text not in thoughts pane:\n{output}")
            self.assertNotIn("auto-steer", commands, f"nudge leaked to command pane:\n{output}")
            self.assertIn("[AI lists dir]", commands, f"read-only echo not in command pane:\n{output}")
            # C-Q is the one-press exit; F1 needs a pair now.
            subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)

    def test_tui_routes_grace_notice_to_thoughts_pane(self):
        # The grace entry rides the same routing: with AI_WRAPUP_ROUNDS=0
        # the budget is followed by the single toolless final request,
        # whose entry banner reads with the conversation, not the tool
        # output.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI tool routing")
        with tempfile.TemporaryDirectory() as workspace:
            endpoint = Endpoint(
                [
                    named_tool_response("list_dir", {"path": "."}),
                    named_tool_response("list_dir", {"path": "."}),
                    text_response("done"),
                ]
            )
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-finalround-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = self.child_env()
            environment.update(
                {
                    "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                    "AI_TIMEOUT_SECONDS": "2",
                    "AI_COMMAND_TIMEOUT_SECONDS": "2",
                    "AI_TOOL_ROUNDS": "2",
                    "AI_WRAPUP_ROUNDS": "0",
                    "PATH": os.environ["PATH"],
                }
            )
            subprocess.run(
                [
                    "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "120", "-y", "30",
                    "-n", server, TUI_EXECUTABLE, "tui", "-C", workspace,
                ],
                env=environment,
                check=True,
                timeout=5,
            )
            self.addCleanup(quiet_tmux_kill_session, server)
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "wrap"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 10
            output = ""
            while time.monotonic() < deadline:
                output = subprocess.run(
                    ["tmux", "capture-pane", "-p", "-t", server, "-S", "-"],
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=5,
                ).stdout
                if "done" in output and "[wrap-up grace entered" in output:
                    break
                time.sleep(0.2)
            thoughts, _, commands = output.partition("AI Command Status")
            self.assertIn(
                "[wrap-up grace entered: 1 request left]", thoughts,
                f"grace banner not in thoughts pane:\n{output}",
            )
            self.assertNotIn("[wrap-up", commands, f"grace banner leaked to command pane:\n{output}")
            self.assertIn("[AI lists dir]", commands, f"read-only echo not in command pane:\n{output}")
            # C-Q is the one-press exit; F1 needs a pair now.
            subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)

    def test_tui_add_dir_flag_is_forwarded(self):
        # The TUI re-execs the backend with reconstructed arguments, so a
        # grant typed on the TUI's own command line must ride along: the
        # cat below would be scope-blocked without the forwarded grant.
        # The granted directory sits under the real home, outside every
        # default root.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI add-dir forwarding")
        outer = tempfile.mkdtemp(prefix=".ai-tui-add-", dir=os.path.expanduser("~"))
        self.addCleanup(shutil.rmtree, outer, True)
        with open(os.path.join(outer, "notes.txt"), "w") as handle:
            handle.write("tui-grant-ok\n")
        with tempfile.TemporaryDirectory() as workspace:
            endpoint = Endpoint([tool_response(f"cat {outer}/notes.txt"), text_response("done")])
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-add-dir-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = self.child_env()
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
                    "--full-access", "--add-dir", outer,
                ],
                env=environment,
                check=True,
                timeout=5,
            )
            self.addCleanup(
                quiet_tmux_kill_session, server
            )
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "go"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            time.sleep(0.5)
            deadline = time.monotonic() + 5
            output = ""
            found = False
            while time.monotonic() < deadline:
                output = subprocess.run(
                    ["tmux", "capture-pane", "-p", "-t", server],
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=5,
                ).stdout
                if "tui-grant-ok" in output:
                    found = True
                    break
                time.sleep(0.2)
            self.assertTrue(found, f"granted-root read not shown in TUI:\n{output}")
            self.assertNotIn("Command blocked", output)

    def test_tui_timeout_flag_is_forwarded(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI timeout forwarding")
        endpoint = Endpoint([text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-timeout-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = self.child_env()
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
        environment = self.child_env()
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
            environment = self.child_env()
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
        environment = self.child_env()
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

    def test_tui_ask_user_round_trips_through_the_input(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the ask_user round trip")
        server = f"ai-tui-ask-{os.getpid()}"
        endpoint = Endpoint([
            named_tool_response("ask_user", {"question": "which database?"}),
            text_response("recorded the choice"),
        ])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        self.addCleanup(quiet_tmux_kill_server)
        environment = self.child_env()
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
                "-s", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)

        def pane():
            return subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout

        deadline = time.monotonic() + 8
        output = ""
        while time.monotonic() < deadline:
            output = pane()
            if "Every command is shown" in output:
                break
            time.sleep(0.2)
        self.assertIn("Every command is shown", output)
        subprocess.run(["tmux", "send-keys", "-t", server, "-l", "pick a database"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        # The question surfaces in the TUI's output area...
        deadline = time.monotonic() + 12
        asking = ""
        while time.monotonic() < deadline:
            asking = pane()
            if "[AI asks]:" in asking:
                break
            time.sleep(0.2)
        self.assertIn("[AI asks]:", asking, f"question never shown in TUI:\n{asking}")
        # ...and the input switches to answer mode for the reply.  The TUI
        # replaces the raw prompt line with its hint text.
        deadline = time.monotonic() + 8
        answerable = ""
        while time.monotonic() < deadline:
            answerable = pane()
            if "type your answer for the model" in answerable:
                break
            time.sleep(0.2)
        self.assertIn(
            "type your answer for the model",
            answerable,
            f"answer mode never shown in TUI:\n{answerable}",
        )
        subprocess.run(["tmux", "send-keys", "-t", server, "-l", "sqlite please"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 15
        answered = ""
        while time.monotonic() < deadline:
            answered = pane()
            if "recorded the choice" in answered:
                break
            time.sleep(0.2)
        self.assertIn(
            "recorded the choice",
            answered,
            f"final response never shown in TUI:\n{answered}",
        )
        # The typed line was the answer, not a new prompt.
        tool_messages = [
            message
            for request in endpoint.requests
            for message in request["messages"]
            if message["role"] == "tool"
        ]
        self.assertEqual(tool_messages[-1]["content"], "sqlite please")

    def test_tui_no_ask_flag_disables_the_question_channel(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the --no-ask forwarding")
        server = f"ai-tui-no-ask-{os.getpid()}"
        endpoint = Endpoint([
            named_tool_response("ask_user", {"question": "which database?"}),
            text_response("carried on regardless"),
        ])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        self.addCleanup(quiet_tmux_kill_server)
        environment = self.child_env()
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
                "-s", server, TUI_EXECUTABLE, "tui", "--no-ask",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)

        def pane():
            return subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout

        deadline = time.monotonic() + 8
        output = ""
        while time.monotonic() < deadline:
            output = pane()
            if "Every command is shown" in output:
                break
            time.sleep(0.2)
        self.assertIn("Every command is shown", output)
        subprocess.run(["tmux", "send-keys", "-t", server, "-l", "pick a database"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        # The disabled channel refuses instead of blocking on an answer,
        # so the run still completes on its own.
        deadline = time.monotonic() + 15
        carried = ""
        while time.monotonic() < deadline:
            carried = pane()
            if "carried on regardless" in carried:
                break
            time.sleep(0.2)
        self.assertIn("carried on regardless", carried, f"run never finished in TUI:\n{carried}")
        # The toggle cannot re-arm a channel the flag locked off.
        subprocess.run(["tmux", "send-keys", "-t", server, "-l", "/ask"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 8
        locked = ""
        while time.monotonic() < deadline:
            locked = pane()
            if "locked OFF by --no-ask" in locked:
                break
            time.sleep(0.2)
        self.assertIn(
            "[ask mode is locked OFF by --no-ask for this run]",
            locked,
            f"toggle not locked in TUI:\n{locked}",
        )

    def test_tui_no_agents_flag_skips_the_instructions_pin(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the --no-agents forwarding")
        # The flag rides to the backend like --no-ask, and the backend
        # owns the pin, so the request body proves the forwarding.
        server = f"ai-tui-no-agents-{os.getpid()}"
        endpoint = Endpoint([text_response("done here")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        self.addCleanup(quiet_tmux_kill_server)
        workspace = self.make_workspace(
            {"AGENTS.md": "Always answer in rhyme.\n"}
        )
        environment = self.child_env()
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
                "-s", server, TUI_EXECUTABLE, "tui", "-C", workspace, "--no-agents",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)

        def pane():
            return subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server],
                check=True,
                capture_output=True,
                text=True,
                timeout=5,
            ).stdout

        deadline = time.monotonic() + 8
        output = ""
        while time.monotonic() < deadline:
            output = pane()
            if "Every command is shown" in output:
                break
            time.sleep(0.2)
        self.assertIn("Every command is shown", output)
        subprocess.run(["tmux", "send-keys", "-t", server, "-l", "go"], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 15
        answered = ""
        while time.monotonic() < deadline:
            answered = pane()
            if "done here" in answered:
                break
            time.sleep(0.2)
        self.assertIn("done here", answered, f"run never finished in TUI:\n{answered}")
        system_text = "".join(
            message.get("content") or ""
            for message in endpoint.requests[0]["messages"]
            if message["role"] == "system"
        )
        self.assertNotIn("AGENTS.md", system_text)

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

    def test_tui_pager_shows_pane_contents_as_text(self):
        # F6 hands the focused pane to the built-in ai viewer on the
        # real tty; the dump must be readable text, not raw pad memory,
        # and the layout must repaint once the viewer exits. Tab moves
        # the focus the pager follows.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the pager view")
        server = f"ai-tui-pager-{os.getpid()}"
        pane_text, session_alive = self.launch_tui(server)
        # The thoughts pane holds the [*] focus at startup.
        subprocess.run(["tmux", "send-keys", "-t", server, "F6"], check=True)
        deadline = time.monotonic() + 5
        paged = ""
        while time.monotonic() < deadline:
            paged = pane_text()
            if "[q] quit" in paged:
                break
            time.sleep(0.1)
        # The viewer names no file, so its status line proves the pager
        # is up; the banner proves the cells became text.
        self.assertIn("[q] quit", paged, f"pager did not open:\n{paged}")
        self.assertIn("Every command is shown", paged, f"dump lost the text:\n{paged}")
        subprocess.run(["tmux", "send-keys", "-t", server, "q"], check=True)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            output = pane_text()
            if "RET submit" in output and "[q] quit" not in output:
                break
            time.sleep(0.1)
        self.assertIn("RET submit", output, f"layout did not repaint:\n{output}")
        self.assertNotIn("[q] quit", output, f"pager screen lingered:\n{output}")
        self.assertTrue(session_alive(), "the pager quit the TUI")
        # Tab moves the focus to the commands pane; F6 must follow it.
        subprocess.run(["tmux", "send-keys", "-t", server, "Tab"], check=True)
        time.sleep(0.3)
        subprocess.run(["tmux", "send-keys", "-t", server, "F6"], check=True)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            paged = pane_text()
            if "[q] quit" in paged:
                break
            time.sleep(0.1)
        self.assertIn("[q] quit", paged, f"pager did not reopen:\n{paged}")
        self.assertNotIn(
            "Every command is shown", paged,
            f"the pager still showed the thoughts pane after Tab:\n{paged}",
        )
        subprocess.run(["tmux", "send-keys", "-t", server, "q"], check=True)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            output = pane_text()
            if "RET submit" in output and "[q] quit" not in output:
                break
            time.sleep(0.1)
        self.assertTrue(session_alive(), "the second pager quit the TUI")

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
        environment = self.child_env()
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

    def test_tui_tab_swaps_maximized_pane_and_f5_restores_split(self):
        # While one pane is maximized, Tab swaps the maximization directly
        # to the other pane — the equal split never appears between the
        # two maximized layouts — and F5 is the single-key way back.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the Tab max swap")
        server = f"ai-tui-tab-swap-{os.getpid()}"
        pane_text, _ = self.launch_tui(server)

        def wait_for(predicate):
            deadline = time.monotonic() + 5
            captured = pane_text()
            while time.monotonic() < deadline:
                if predicate(captured):
                    return captured
                time.sleep(0.2)
                captured = pane_text()
            return captured

        subprocess.run(["tmux", "send-keys", "-t", server, "F2"], check=True)
        output = wait_for(lambda text: "AI Command Status" not in text)
        self.assertNotIn(
            "AI Command Status", output, f"F2 did not maximize the thoughts pane:\n{output}"
        )
        # Tab maximizes the commands pane directly, keeping the thoughts
        # border out of the picture.
        subprocess.run(["tmux", "send-keys", "-t", server, "Tab"], check=True)
        output = wait_for(lambda text: "AI Command Status [*]" in text)
        self.assertIn(
            "AI Command Status [*]", output, f"Tab did not maximize the commands pane:\n{output}"
        )
        self.assertNotIn(
            "User & AI Thoughts", output, f"Tab dropped back to the split:\n{output}"
        )
        # A second Tab swaps back to the maximized thoughts pane the same way.
        subprocess.run(["tmux", "send-keys", "-t", server, "Tab"], check=True)
        output = wait_for(lambda text: "User & AI Thoughts [*]" in text)
        self.assertIn(
            "User & AI Thoughts [*]", output, f"Tab did not swap back to the thoughts pane:\n{output}"
        )
        self.assertNotIn(
            "AI Command Status", output, f"the commands pane survived the swap back:\n{output}"
        )
        # F5 restores the equal split: both borders visible again.
        subprocess.run(["tmux", "send-keys", "-t", server, "F5"], check=True)
        output = wait_for(lambda text: "AI Command Status" in text)
        self.assertIn("AI Command Status", output, f"F5 did not restore the commands pane:\n{output}")
        self.assertIn(
            "User & AI Thoughts", output, f"F5 lost the thoughts pane on restore:\n{output}"
        )
        # C-Q is the one-press exit.
        subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)

    def test_tui_labels_are_colorized(self):
        # The TUI renders the shared label classes as color pairs: user
        # prompts green, AI responses cyan, and the [btw] side-answer
        # channel cyan too — the same classes the plain terminal
        # colorizes with ANSI escapes.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI label colors")
        endpoint = Endpoint([text_response("hello there"), text_response("side answer")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-colors-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = self.child_env()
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
                "-s", server, TUI_EXECUTABLE, "tui",
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)

        def pane_text():
            return subprocess.run(
                ["tmux", "capture-pane", "-e", "-p", "-t", server],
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
        subprocess.run(["tmux", "send-keys", "-t", server, "hi", "Enter"], check=True)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            output = pane_text()
            if "hello there" in output:
                break
            time.sleep(0.2)
        self.assertIn(
            "\x1b[1m\x1b[32m[You]", output, f"the [You] label is not green:\n{output}"
        )
        self.assertIn(
            "\x1b[1m\x1b[36m[AI Response]", output,
            f"the [AI Response] label is not cyan:\n{output}"
        )
        # /btw asks a side question; its [btw] answer lines ride the AI class.
        subprocess.run(
            ["tmux", "send-keys", "-t", server, "/btw what color is this", "Enter"],
            check=True, timeout=5,
        )
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            output = pane_text()
            if "side answer" in output:
                break
            time.sleep(0.2)
        self.assertIn(
            "\x1b[1m\x1b[36m[btw]", output, f"the [btw] label is not cyan:\n{output}"
        )
        # /undo with nothing applied prints a bare status line — the same
        # magenta class the [treadmill notice sent] notice rides.
        subprocess.run(["tmux", "send-keys", "-t", server, "/undo", "Enter"], check=True)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            output = pane_text()
            if "nothing to revert" in output:
                break
            time.sleep(0.2)
        self.assertIn(
            "\x1b[1m\x1b[35m[undo]", output, f"the [undo] label is not magenta:\n{output}"
        )
        # C-Q is the one-press exit.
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
        environment = self.child_env()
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

    def test_tui_long_prompt_echo_keeps_its_wrapped_rows(self):
        # A prompt long enough to soft-wrap in the input window is still one
        # logical line, and the [You] echo must wrap it into width-fitted
        # rows the pane's line bookkeeping counts. Written as a single pad
        # row, its paint spills onto uncounted rows and the next write —
        # the response marker — lands mid-prompt, erasing the tail.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the long-prompt echo")
        server = f"ai-tui-long-echo-{os.getpid()}"
        pane_text, _ = self.launch_tui(server)
        prompt = (
            "please summarize the quarterly numbers paying attention to whether the "
            "growth trend holds across every region including the northern districts "
            "the southern coast and the faraway islands"
        )
        subprocess.run(["tmux", "send-keys", "-t", server, "-l", prompt], check=True)
        subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
        deadline = time.monotonic() + 8
        exchanged = ""
        while time.monotonic() < deadline:
            exchanged = pane_text()
            if "done" in exchanged and exchanged.count("[You]:") >= 2:
                break
            time.sleep(0.2)
        rows = [
            line[1:].rstrip("│").rstrip()
            for line in exchanged.splitlines()
            if line.startswith("│")
        ]
        # The echo's first row sits under its cue.
        cue = next((i for i, row in enumerate(rows) if row == "[You]:"), -1)
        self.assertGreaterEqual(cue, 0, f"no [You]: cue row:\n{exchanged}")
        self.assertTrue(
            cue + 1 < len(rows) and rows[cue + 1].startswith("please summarize"),
            f"first echo row missing under the cue:\n{exchanged}",
        )
        # The wrapped tail owns a row of its own, untouched by the response.
        tail = next((i for i, row in enumerate(rows) if "faraway islands" in row), -1)
        self.assertGreater(tail, cue, f"wrapped prompt tail row missing:\n{exchanged}")
        self.assertNotIn(
            "[AI Response]", rows[tail], f"response marker overwrote the tail row:\n{exchanged}"
        )
        marker = next(
            (i for i, row in enumerate(rows) if row.startswith("[AI Response]")), -1
        )
        self.assertGreater(marker, tail, f"response marker not below the full echo:\n{exchanged}")
        self.assertNotIn(
            "islands", rows[marker], f"echo text smeared onto the response row:\n{exchanged}"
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
            if "Command and tool output fold on screen" in output:
                break
            time.sleep(0.2)
        self.assertIn(
            "Command and tool output fold on screen", output, f"TUI --quiet banner missing:\n{output}"
        )

    def test_tui_undo_report_lands_in_the_thoughts_pane(self):
        # /undo output belongs with the model-visible notes, not the
        # command scroll: the "[undo" rows route to the thoughts pane
        # like the quiet-mode notices, and the file really reverted.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the TUI /undo report")
        with tempfile.TemporaryDirectory() as workspace:
            path = os.path.join(workspace, "app.txt")
            with open(path, "w", encoding="utf-8") as handle:
                handle.write("alpha\n")
            patch = (
                "app.txt\n"
                "<<<<<<< SEARCH\n"
                "alpha\n"
                "=======\n"
                "ALPHA\n"
                ">>>>>>> REPLACE\n"
            )
            endpoint = Endpoint(
                [
                    named_tool_response("search_replace", {"patch": patch}),
                    text_response("patched it"),
                ]
            )
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-undo-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = self.child_env()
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
            self.addCleanup(quiet_tmux_kill_session, server)
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "diagnose"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            # The turn must finish first: the journal entry only exists
            # once the patch has been applied.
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
                if "patched it" in output:
                    break
                time.sleep(0.2)
            self.assertIn("patched it", output, f"first reply never shown in TUI:\n{output}")
            subprocess.run(["tmux", "send-keys", "-t", server, "/undo"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 8
            undone = ""
            while time.monotonic() < deadline:
                undone = subprocess.run(
                    ["tmux", "capture-pane", "-p", "-t", server],
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=5,
                ).stdout
                if "[undo] reverted 1 hunk in app.txt." in undone:
                    break
                time.sleep(0.2)
            thoughts = undone.split("AI Command Status")[0]
            self.assertIn(
                "[undo] reverted 1 hunk in app.txt.",
                thoughts,
                f"undo report missing from the thoughts pane:\n{undone}",
            )
            with open(path, encoding="utf-8") as handle:
                self.assertEqual(handle.read(), "alpha\n")
            # C-Q is the one-press exit; F1 needs a pair now.
            subprocess.run(["tmux", "send-keys", "-t", server, "C-q"], check=True)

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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
                    named_tool_response("search_replace", {"patch": patch}),
                    text_response("done"),
                ]
            )
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-patch-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = self.child_env()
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

    def test_tui_patch_landed_updates_status_border(self):
        # The [patch applied] line feeds the commands border — and the
        # thoughts border while F2 hides the commands pane — with the
        # patch summary; an undo drops it again, since the border must
        # not advertise a patch that no longer landed.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the TUI patch border")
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
                    named_tool_response("search_replace", {"patch": patch}),
                    text_response("done"),
                ]
            )
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-patch-border-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = self.child_env()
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
            self.addCleanup(quiet_tmux_kill_session, server)
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "patch it"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                output = self.capture_tui(server)
                if "Patch decision: a allow" in output:
                    break
                time.sleep(0.2)
            self.assertIn("Patch decision: a allow", output, f"decision prompt not shown:\n{output}")
            subprocess.run(["tmux", "send-keys", "-t", server, "a"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                output = self.capture_tui(server)
                if "Patch (+1 -1 1 file)" in output:
                    break
                time.sleep(0.2)
            self.assertIn("Patch (+1 -1 1 file)", output, f"commands border never showed the patch:\n{output}")
            # The segment joins the base with a single-spaced " - ", never
            # a doubled space.
            self.assertNotIn("  Patch (", output, f"border doubled the space before the patch:\n{output}")
            # Only the border carries the "Patch (" form: the touched file
            # count rides there, not the names.
            border_rows = [line for line in output.splitlines() if "Patch (+1 -1" in line]
            self.assertTrue(border_rows, f"patch summary not on a border row:\n{output}")
            self.assertNotIn("app.txt", border_rows[0], f"border carried file names:\n{border_rows[0]}")
            # F2 hides the commands pane; the facts its border carried move
            # to the thoughts one — the landed patch included.
            subprocess.run(["tmux", "send-keys", "-t", server, "F2"], check=True)
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                output = self.capture_tui(server)
                if "Patch (+1 -1 1 file)" in output:
                    break
                time.sleep(0.2)
            self.assertIn("Patch (+1 -1 1 file)", output, f"thoughts border never showed the patch:\n{output}")
            self.assertIn("User & AI Thoughts", output)
            # The undo reverts the patch, so the border drops the segment.
            subprocess.run(["tmux", "send-keys", "-t", server, "/undo"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                output = self.capture_tui(server)
                if "[undo] reverted" in output and "Patch (+1 -1" not in output:
                    break
                time.sleep(0.2)
            self.assertIn("[undo] reverted", output, f"undo output never shown:\n{output}")
            self.assertNotIn("Patch (+1 -1", output, f"border kept the reverted patch:\n{output}")
            with open(target) as handle:
                self.assertEqual(handle.read(), "before\n")

    def test_tui_patch_border_counts_files(self):
        # A multi-file patch keeps the border short: the count grows with
        # the patch, the names never ride the border.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for the TUI patch border")
        with tempfile.TemporaryDirectory() as workspace:
            for name, body in (("alpha.txt", "before-a\n"), ("beta.txt", "before-b\n")):
                with open(os.path.join(workspace, name), "w") as handle:
                    handle.write(body)
            patch = (
                "alpha.txt\n"
                "<<<<<<< SEARCH\n"
                "before-a\n"
                "=======\n"
                "after-a\n"
                ">>>>>>> REPLACE\n"
                "beta.txt\n"
                "<<<<<<< SEARCH\n"
                "before-b\n"
                "=======\n"
                "after-b\n"
                ">>>>>>> REPLACE\n"
            )
            endpoint = Endpoint(
                [
                    named_tool_response("search_replace", {"patch": patch}),
                    text_response("done"),
                ]
            )
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-patch-count-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = self.child_env()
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
            self.addCleanup(quiet_tmux_kill_session, server)
            time.sleep(0.5)
            subprocess.run(["tmux", "send-keys", "-t", server, "patch it"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                output = self.capture_tui(server)
                if "Patch decision: a allow" in output:
                    break
                time.sleep(0.2)
            self.assertIn("Patch decision: a allow", output, f"decision prompt not shown:\n{output}")
            subprocess.run(["tmux", "send-keys", "-t", server, "a"], check=True)
            subprocess.run(["tmux", "send-keys", "-t", server, "Enter"], check=True)
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                output = self.capture_tui(server)
                if "Patch (+2 -2 2 files)" in output:
                    break
                time.sleep(0.2)
            # The border row counts the files; the names stay pane rows.
            border_rows = [line for line in output.splitlines() if "Patch (+2 -2" in line]
            self.assertTrue(border_rows, f"patch summary never reached the border:\n{output}")
            self.assertNotIn("alpha.txt", border_rows[0], f"border carried file names:\n{border_rows[0]}")
            self.assertNotIn("beta.txt", border_rows[0], f"border carried file names:\n{border_rows[0]}")
            for name, body in (("alpha.txt", "after-a\n"), ("beta.txt", "after-b\n")):
                with open(os.path.join(workspace, name)) as handle:
                    self.assertEqual(handle.read(), body)

    def test_tui_multiline_banner_matches_input_keys(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI input rendering")

        server = f"ai-tui-banner-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = self.child_env()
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
        path = os.path.join(home, ".ai", "settings.json")
        with open(path, encoding="utf-8") as handle:
            content = handle.read()
        self.assertIn('"AI_MODEL": "glm-5.3"', content)
        self.assertTrue(content.startswith("{"))
        self.assertIsInstance(json.loads(content), dict)
        self.assertEqual(json.loads(content)["env"]["AI_LANDLOCK"], "1")
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)
        self.assertEqual(os.stat(os.path.join(home, ".ai")).st_mode & 0o777, 0o700)

    def test_tui_init_config_refuses_overwrite(self):
        home = self.make_settings_home('{\n  "env": {\n    "AI_MODEL": "keep"\n  }\n}\n')
        process = subprocess.run(
            [EXECUTABLE, "tui", "--init-config"],
            text=True,
            capture_output=True,
            env={"PATH": os.environ["PATH"], "HOME": home},
            timeout=5,
        )
        self.assertEqual(process.returncode, 1)
        self.assertIn("already exists", process.stderr)
        with open(os.path.join(home, ".ai", "settings.json"), encoding="utf-8") as handle:
            self.assertEqual(handle.read(), '{\n  "env": {\n    "AI_MODEL": "keep"\n  }\n}\n')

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
        environment = self.child_env()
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
        environment = self.child_env()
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
        self.assertRegex(result.stdout, r"\[AI is working \(\d+s, round 1/128, patch 0\)\]")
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

    def test_waiting_heartbeat_counts_the_turns_rounds(self):
        # The heartbeat names the round in flight — the second response of
        # a tool-calling turn is round 2 of the round limit, the wrap-up
        # pair absent until the turn passes its budget, the patch
        # count at zero while nothing has landed — and the banner beside
        # it carries the same segment the TUI turns into its border. With
        # the grace collapsed the pair still cannot appear before the
        # budget.
        result, endpoint = self.run_agent(
            [tool_response("true"), SlowResponse(["late\n"], interval=4.5), text_response("done")],
            "go\n\n/exit\n\n",
            full_access=True,
            extra_env={"AI_TIMEOUT_SECONDS": "10"},
            timeout=30,
        )
        self.assertRegex(result.stdout, r"\[AI is working \(\d+s, round 2/128, patch 0\)\]")
        self.assertIn("[AI request active, round 1/128, patch 0]", result.stdout)
        self.assertIn("[AI request active, round 2/128, patch 0]", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)
        quiet, _ = self.run_agent(
            [tool_response("true"), SlowResponse(["late\n"], interval=4.5), text_response("done")],
            "go\n\n/exit\n\n",
            full_access=True,
            extra_env={"AI_TIMEOUT_SECONDS": "10", "AI_WRAPUP_ROUNDS": "0"},
            timeout=30,
        )
        self.assertRegex(quiet.stdout, r"\[AI is working \(\d+s, round 2/128, patch 0\)\]")
        self.assertNotIn(", wrapup", quiet.stdout)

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
        self.assertNotIn("AI is working", result.stdout)
        self.assertIn("late", result.stdout)
        self.assertEqual(len(endpoint.requests), 1)

    def test_tui_working_border_counts_the_wait(self):
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI streaming output")
        endpoint = Endpoint([SlowResponse(["late\n"], interval=3.0), text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-wait-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = self.child_env()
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
            if "AI is working (2s, round 1/128, patch 0)" in output:
                break
            time.sleep(0.2)
        self.assertIn("AI is working (2s, round 1/128, patch 0)", output)

    def test_tui_working_border_counts_the_round(self):
        # The border's round pair re-reads each request's banner: the
        # second response of a tool-calling turn shows round 2 while it
        # waits, not the round 1 the first banner carried.
        if shutil.which("tmux") is None:
            self.skipTest("tmux is required for TUI working status")
        with tempfile.TemporaryDirectory() as workspace:
            endpoint = Endpoint(
                [tool_response("true"), SlowResponse(["late\n"], interval=4.0), text_response("done")]
            )
            self.addCleanup(endpoint.thread.join, timeout=2)
            self.addCleanup(endpoint.close)
            server = f"ai-tui-round-{os.getpid()}"
            quiet_tmux_kill_server()
            self.addCleanup(quiet_tmux_kill_server)
            environment = self.child_env()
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
                    "-n", server, TUI_EXECUTABLE, "tui", "-C", workspace,
                    "--full-access",
                ],
                env=environment,
                check=True,
                timeout=5,
            )
            self.addCleanup(quiet_tmux_kill_session, server)
            time.sleep(0.3)
            subprocess.run(
                ["tmux", "send-keys", "-t", server, "go", "Enter"], check=True, timeout=5
            )
            deadline = time.monotonic() + 10
            output = ""
            while time.monotonic() < deadline:
                output = self.capture_tui(server)
                if "AI is working (2s, round 2/128, patch 0)" in output:
                    break
                time.sleep(0.2)
            self.assertIn("AI is working (2s, round 2/128, patch 0)", output)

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
        environment = self.child_env()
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
        endpoint = Endpoint([named_tool_response("job", {"action": "start", "command": "sleep 6"}), text_response("done")])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        server = f"ai-tui-jobs-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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
        environment = self.child_env()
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

    def test_tui_command_steering_ack_lands_on_its_own_row(self):
        # A shell command's output often ends without a newline, and the
        # command wait path ends live input at teardown by printing the
        # queued-steering acknowledgment. That notice must start on its
        # own row: the TUI swallows it by line prefix, so an ack glued
        # onto the unterminated command tail defeats the swallow and the
        # steering text prints a second time — the live-steering double
        # echo. The request wait path breaks the line before its ack for
        # the same reason; the command path must keep the same order.
        endpoint = Endpoint(
            [
                tool_response("printf steer-tail; sleep 4"),
                text_response("done"),
            ]
        )
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        workspace = self.make_workspace({})
        server = f"ai-tui-cmd-steer-{os.getpid()}"
        quiet_tmux_kill_server()
        self.addCleanup(quiet_tmux_kill_server)
        environment = self.child_env()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "30",
                "AI_COMMAND_TIMEOUT_SECONDS": "15",
                "PATH": os.environ["PATH"],
            }
        )
        subprocess.run(
            [
                "tmux", "-f", "/dev/null", "new-session", "-d", "-x", "100", "-y", "24",
                "-s", server, TUI_EXECUTABLE, "tui", "-C", workspace,
            ],
            env=environment,
            check=True,
            timeout=5,
        )
        self.addCleanup(quiet_tmux_kill_session, server)
        time.sleep(0.3)
        subprocess.run(
            ["tmux", "send-keys", "-t", server, "go", "Enter"], check=True, timeout=5
        )
        # Allow the command, then wait for its unterminated output tail.
        deadline = time.monotonic() + 10
        output = ""
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "Command decision: a allow" in output:
                break
            time.sleep(0.2)
        self.assertIn("Command decision: a allow", output, f"decision prompt missing:\n{output}")
        subprocess.run(
            ["tmux", "send-keys", "-t", server, "a", "Enter"], check=True, timeout=5
        )
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            output = self.capture_tui(server)
            if "steer-tail" in output:
                break
            time.sleep(0.2)
        self.assertIn("steer-tail", output, f"command output missing:\n{output}")
        # The command sleeps well past this submission, so the direction
        # lands inside the command's live-steering window.
        time.sleep(0.5)
        subprocess.run(
            ["tmux", "send-keys", "-t", server,
             "you can take over and continue on the TODO brief", "Enter"],
            check=True,
            timeout=5,
        )
        # The command ends, the acknowledgment prints, and the post-command
        # steering prompt follows it; capture the full scrollback so a
        # glued row cannot hide below the visible window.
        deadline = time.monotonic() + 15
        full = ""
        while time.monotonic() < deadline:
            full = subprocess.run(
                ["tmux", "capture-pane", "-p", "-t", server, "-S", "-"],
                check=True, capture_output=True, text=True, timeout=5,
            ).stdout
            if "Next request: s steer" in full:
                break
            time.sleep(0.2)
        self.assertIn(
            "Next request: s steer", full, f"post-command prompt missing:\n{full}"
        )
        time.sleep(0.5)
        full = subprocess.run(
            ["tmux", "capture-pane", "-p", "-t", server, "-S", "-"],
            check=True, capture_output=True, text=True, timeout=5,
        ).stdout
        steering = "you can take over and continue on the TODO brief"
        self.assertEqual(
            full.count(steering),
            1,
            f"steering text printed {full.count(steering)} time(s) — the queue "
            f"acknowledgment escaped the TUI swallow:\n{full}",
        )
        self.assertNotIn(
            "steer-tail[live steering", full, f"ack glued onto the command tail:\n{full}"
        )


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
