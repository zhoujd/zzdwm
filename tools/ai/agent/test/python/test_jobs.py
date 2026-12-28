# SPDX-License-Identifier: GPL-3.0-or-later
import fcntl
import json
import os
import pty
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time
import unittest

from harness import (
    AgentHarness, EXECUTABLE, read_until, register_pty_cleanup,
    register_reap_cleanup, claim_pty_controlling_terminal, tool_response,
    named_tool_response, text_response, ProgressTestRunner, Endpoint,
    SlowResponse
)


def landlock_supported():
    try:
        major, minor = os.uname().release.split(".")[:2]
        return (int(major), int(minor)) >= (5, 13)
    except ValueError:
        return False

class JobTests(AgentHarness):

    def test_start_job_status_and_stop_round_trip(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("job", {"action": "start", "command": "echo job-output; sleep 30"}),
                named_tool_response("job", {"action": "status", "id": 1}),
                named_tool_response("job", {"action": "stop", "id": 1}),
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
                named_tool_response("job", {"action": "start", "command": "seq 1 50000; sleep 30"}),
                named_tool_response("job", {"action": "status", "id": 1}),
                named_tool_response("job", {"action": "stop", "id": 1}),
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
                named_tool_response("job", {"action": "start", "command": "printf 'alpha\\nbeta\\n'; sleep 30"}),
                named_tool_response("job", {"action": "status"}),
                named_tool_response("job", {"action": "stop", "id": 1}),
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

    def test_start_job_requires_approval(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("job", {"action": "start", "command": "sleep 30"}),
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
                named_tool_response("job", {"action": "start", "command": "trap '' TERM; while :; do sleep 1; done"}),
                named_tool_response("job", {"action": "stop", "id": 1}),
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
                named_tool_response("job", {"action": "start", "command": 'read -r v; echo "read:[$v]"'}),
                named_tool_response("job", {"action": "status", "id": 1}),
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

    def test_job_start_is_exempt_from_command_timeout(self):
        # The command timeout bounds foreground commands only: a started
        # job outlives it, and the later status poll sees the job finish.
        result, endpoint = self.run_agent(
            [
                named_tool_response("job", {"action": "start", "command": "sleep 2; echo slept-well"}),
                named_tool_response("job", {"action": "status", "id": 1}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
            command_timeout="1",
            # The delayed reply rides the same request the status poll
            # waits on, so the API timeout must outlive the delay: at
            # the default 2s the request would time out and retry its
            # way past the job's own 2s sleep.
            api_timeout="10",
            delay=3,
            timeout=30,
        )
        replies = self.tool_replies(endpoint, 2)
        self.assertIn("[job 1 started]", replies[0]["content"])
        self.assertIn("exempt from the command timeout", replies[0]["content"])
        self.assertNotIn("command timed out", replies[0]["content"])
        self.assertIn("slept-well", replies[1]["content"])
        self.assertIn("exit status 0", replies[1]["content"])

    def test_job_status_reports_job_control_stop_as_paused(self):
        # A job that stops itself with SIGSTOP surfaces as paused, and
        # agent exit still cleans it up.
        result, endpoint = self.run_agent(
            [
                named_tool_response("job", {"action": "start", "command": "kill -STOP $$; sleep 30"}),
                named_tool_response("job", {"action": "status", "id": 1}),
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
        # job stop SIGCONTs a job-control-stopped child before SIGTERM so
        # it dies with 143 instead of lingering for the SIGKILL.
        result, endpoint = self.run_agent(
            [
                named_tool_response("job", {"action": "start", "command": "kill -STOP $$; sleep 30"}),
                named_tool_response("job", {"action": "stop", "id": 1}),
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
                named_tool_response("job", {"action": "start", "command": "sleep 30"}),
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
                named_tool_response("job", {"action": "status"}),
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
                named_tool_response("job", {"action": "status", "id": 9}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
        )
        self.assertIn("no job with id 9", self.tool_replies(endpoint, 1)[0]["content"])

    def test_job_list_action_reports_no_jobs(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("job", {"action": "list"}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
        )
        self.assertIn("no jobs", result.stdout)
        self.assertIn("No jobs have been started.", self.tool_replies(endpoint, 1)[0]["content"])
        self.assertIn("[bye]", result.stdout)

    def test_job_unknown_action_is_malformed(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("job", {"action": "bogus"}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
        )
        self.assertIn("malformed or missing tool arguments", result.stdout)
        self.assertIn("malformed or missing tool arguments", self.tool_replies(endpoint, 1)[0]["content"])
        self.assertIn("[bye]", result.stdout)

    def test_job_start_without_command_is_malformed(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("job", {"action": "start"}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
        )
        self.assertIn("malformed or missing tool arguments", result.stdout)
        self.assertIn("malformed or missing tool arguments", self.tool_replies(endpoint, 1)[0]["content"])
        self.assertIn("[bye]", result.stdout)

    def test_job_stop_without_id_is_malformed(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("job", {"action": "stop"}),
                text_response("done"),
            ],
            "go\n\n/exit\n\n",
            full_access=True,
        )
        self.assertIn("malformed or missing tool arguments", result.stdout)
        self.assertIn("malformed or missing tool arguments", self.tool_replies(endpoint, 1)[0]["content"])
        self.assertIn("[bye]", result.stdout)

    @unittest.skipUnless(landlock_supported(), "kernel predates Landlock")
    def test_start_job_landlock_confines_home_write(self):
        # The probe needs a home outside every granted root, but the
        # real HOME carries the operator's settings file, which the
        # parser can refuse at startup; a scratch home parked under the
        # real one keeps the confinement target outside the workspace
        # and the run's roots without reading the operator's ~/.ai.
        home = self.make_settings_home(base=os.path.expanduser("~"))
        probe = os.path.join(home, "ai-landlock-probe")
        workspace = self.make_workspace({"keep": "x"})
        result, endpoint = self.run_agent(
            [
                named_tool_response("job", {"action": "start", "command": "echo probe > $HOME/ai-landlock-probe; sleep 30"}),
                named_tool_response("job", {"action": "status", "id": 1}),
                named_tool_response("job", {"action": "stop", "id": 1}),
                text_response("done"),
            ],
            "go\n\na\n\na\n\n/exit\n\n",
            workspace=workspace,
            delay=0.5,
            extra_env={"HOME": home},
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
                named_tool_response("job", {"action": "start", "command": "echo tmp-job-output; sleep 30"}),
                named_tool_response("job", {"action": "status", "id": 1}),
                named_tool_response("job", {"action": "stop", "id": 1}),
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
                named_tool_response("job", {"action": "start", "command": "echo home-job-output; sleep 30"}),
                named_tool_response("job", {"action": "status", "id": 1}),
                named_tool_response("job", {"action": "stop", "id": 1}),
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
                named_tool_response("job", {"action": "start", "command": "echo nohome-job-output; sleep 30"}),
                named_tool_response("job", {"action": "status", "id": 1}),
                named_tool_response("job", {"action": "stop", "id": 1}),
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
                    "job",
                    {
                        "action": "start",
                        "command": (
                            "if head -c 1 /dev/tty >/dev/null 2>&1; "
                            "then echo attached-tty; else echo detached-no-tty; fi"
                        )
                    },
                ),
                named_tool_response("job", {"action": "status", "id": 1}),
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
                named_tool_response("search_replace", {"patch": change}),
                named_tool_response("search_replace", {"patch": confirm}),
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

    def test_one_shot_api_timeout_exit_code(self):
        # A receive stall — the endpoint takes the request, then never
        # answers — is a transient flake now, so the run retries the
        # ladder before dying: exit 124 arrives only once the attempt
        # budget is spent. Each scripted reply reads the request, then
        # holds the connection silent past the quiet-period deadline.
        stall = SlowResponse([("late\n", 5)])
        endpoint = Endpoint([stall] * 5)
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        process = subprocess.Popen(
            [EXECUTABLE, "-e", "diagnose"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env={
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "1",
                "PATH": os.environ["PATH"],
            },
        )
        register_reap_cleanup(self, process)
        output, _ = process.communicate(timeout=45)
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
        self.assertNotIn("job", tool_names)
        self.assertIn("read_file", tool_names)
        self.assertIn("search_replace", tool_names)
        self.assertIn("task_state", tool_names)
        tool_reply = self.tool_replies(endpoint, 1)[-1]
        self.assertIn("disabled by --no-shell", tool_reply["content"])
        self.assertIn("done", result.stdout)

    def test_no_vcs_blocks_git_push_job(self):
        # A backgrounded push is still a push: the job tool gets the same
        # guard as the terminal tool, full access included.
        result, endpoint = self.run_agent(
            [
                named_tool_response("job", {"action": "start", "command": "git push origin master"}),
                text_response("done"),
            ],
            exec_prompt="ship it",
            flags=("--no-vcs", "--full-access"),
            timeout=30,
        )
        tool_reply = self.tool_replies(endpoint, 1)[-1]
        self.assertIn("disabled by --no-vcs", tool_reply["content"])
        self.assertNotIn("[job 1 started]", result.stdout)
        self.assertIn("done", result.stdout)

    def test_commit_gate_blocks_attribution_job(self):
        # The job tool shares the terminal gate, and the gate is
        # default-on: no --no-vcs flag is set here, yet a backgrounded
        # commit carrying a footer is refused even under full access.
        result, endpoint = self.run_agent(
            [
                named_tool_response(
                    "job",
                    {"action": "start", "command": 'git commit -m "ship it\n\nGenerated with Claude Code"'},
                ),
                text_response("done"),
            ],
            exec_prompt="ship it",
            flags=("--full-access",),
            timeout=30,
        )
        tool_reply = self.tool_replies(endpoint, 1)[-1]
        self.assertIn(
            "attribution footers are refused by the commit-convention gate",
            tool_reply["content"],
        )
        self.assertIn("Generated with", tool_reply["content"])
        self.assertNotIn("[job 1 started]", result.stdout)
        self.assertIn("done", result.stdout)

    def test_commit_gate_blocks_merge_job(self):
        # Full access does not waive the gate for a backgrounded merge
        # either: the job is refused with the rebase hint and never
        # spawns.
        result, endpoint = self.run_agent(
            [
                named_tool_response("job", {"action": "start", "command": "git merge origin/master"}),
                text_response("done"),
            ],
            exec_prompt="merge it",
            flags=("--full-access",),
            timeout=30,
        )
        tool_reply = self.tool_replies(endpoint, 1)[-1]
        self.assertIn(
            "git merge is refused by the commit-convention gate",
            tool_reply["content"],
        )
        self.assertIn("land branches by rebasing", tool_reply["content"])
        self.assertNotIn("[job 1 started]", result.stdout)
        self.assertIn("done", result.stdout)


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
