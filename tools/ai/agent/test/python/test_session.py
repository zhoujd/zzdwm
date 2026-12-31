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
    tool_response, named_tool_response, text_response,
    task_state_response, ProgressTestRunner, Endpoint
)

class SessionTests(AgentHarness):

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
                named_tool_response("search_replace", {"patch": keep_patch}),
                named_tool_response("search_replace", {"patch": drop_patch}),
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
            transcript = os.path.join(self.session_store(workspace), "tasks", "work.t0.jsonl")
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
            self.assertIn(f"{self.session_store(workspace)}/tasks/work.t0.jsonl", parent_body)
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
            tasks_dir = os.path.join(self.session_store(workspace), "tasks")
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
            # No session means no reservation anywhere: neither the
            # workspace nor the store's tasks directory appears.
            self.assertFalse(os.path.exists(os.path.join(workspace, ".ai")))
            self.assertFalse(os.path.exists(os.path.join(self.session_store(workspace), "tasks")))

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
                f"{self.session_store(workspace)}/tasks/work.t0.jsonl",
                json.dumps(endpoint.requests[0]),
            )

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

    def test_resume_repairs_dangling_tool_calls(self):
        # A run that dies mid-round leaves the transcript ending in an
        # assistant tool_calls message with no results behind it, and
        # replaying that shape verbatim is what strict endpoints
        # reject. Resume pairs the unanswered call with a placeholder
        # tool result inside the restored window and says so on a
        # notice line, while the placeholder rides the window only and
        # never reaches the saved transcript.
        with tempfile.TemporaryDirectory() as workspace:
            path = os.path.join(workspace, "custom.jsonl")
            with open(path, "w", encoding="utf-8") as handle:
                handle.write(
                    '{"role":"user","content":"list files"}\n'
                    '{"role":"assistant","content":null,"tool_calls":[{"id":"c1",'
                    '"type":"function","function":{"name":"run_terminal_command",'
                    '"arguments":"{\\"command\\":\\"ls\\"}"}}]}\n'
                )
            result, endpoint = self.run_agent(
                [text_response("done")],
                "next\n\n/exit\n\n",
                cwd=workspace,
                flags=("--resume", "custom.jsonl"),
            )
            self.assertIn(
                "[session] resumed 2 messages from custom.jsonl", result.stdout
            )
            self.assertIn(
                "[session] transcript ended mid-round: 1 unanswered tool call"
                " got placeholder results",
                result.stdout,
            )
            messages = endpoint.requests[0]["messages"]
            assistant = next(m for m in messages if m.get("tool_calls"))
            tool = next(m for m in messages if m.get("role") == "tool")
            self.assertEqual(tool["tool_call_id"], "c1")
            self.assertGreater(messages.index(tool), messages.index(assistant))
            self.assertIn("ended before this call result arrived", tool["content"])
            users = [m for m in messages if m["role"] == "user"]
            self.assertEqual(users[-1]["content"], "next")
            with open(path, encoding="utf-8") as handle:
                saved = handle.read()
        self.assertNotIn("ended before this call result arrived", saved)
        self.assertTrue(saved.endswith('{"role":"assistant","content":"done"}\n'))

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

    # -- The undo journal's session records -------------------------------

    def test_session_replays_the_undo_journal_on_continue(self):
        # _undo records ride the transcript beside _patch ones, so
        # --continue rebuilds the stack and /undo can revert a patch that
        # landed before the restart.
        workspace = self.make_workspace({"app.txt": "alpha\nbeta\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "alpha\n"
            "=======\n"
            "ALPHA\n"
            ">>>>>>> REPLACE\n"
        )
        self.run_agent(
            [
                named_tool_response("search_replace", {"patch": patch}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
            full_access=True,
            cwd=workspace,
            flags=("-S", "session"),
            timeout=30,
        )
        records = [line for line in self.read_session(workspace) if line.get("role") == "_undo"]
        self.assertEqual(len(records), 1)
        record = records[0]["content"]
        if isinstance(record, str):
            record = json.loads(record)
        self.assertEqual(record["patch"], patch)
        self.assertEqual(record["touched"], "app.txt")
        self.assertEqual(record["hunks"], 1)
        self.assertEqual(record["first"], "ALPHA")
        result, _ = self.run_agent(
            [text_response("fresh reply")],
            "/undo\n\n/exit\n\n",
            full_access=True,
            cwd=workspace,
            flags=("--continue",),
            timeout=30,
        )
        self.assertIn("[session] restored the undo journal: 1 entry", result.stdout)
        self.assertIn("[undo] reverted 1 hunk in app.txt.", result.stdout)
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "alpha\nbeta\n")

    def test_undo_pop_record_corrects_the_worklog_on_continue(self):
        # The _undopop record withdraws the journal entry and the worklog
        # entry it matched, so a later --continue claims neither.
        workspace = self.make_workspace({"app.txt": "alpha\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "alpha\n"
            "=======\n"
            "ALPHA\n"
            ">>>>>>> REPLACE\n"
        )
        self.run_agent(
            [
                named_tool_response("search_replace", {"patch": patch}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
            full_access=True,
            cwd=workspace,
            flags=("-S", "session"),
            timeout=30,
        )
        self.run_agent(
            [text_response("after the undo")],
            "/undo\n\n/exit\n\n",
            full_access=True,
            cwd=workspace,
            flags=("--continue",),
            timeout=30,
        )
        popped = [line for line in self.read_session(workspace) if line.get("role") == "_undopop"]
        self.assertEqual(len(popped), 1)
        result, endpoint = self.run_agent(
            [text_response("fresh reply")],
            "turn\n\n/exit\n\n",
            cwd=workspace,
            flags=("--continue",),
            timeout=30,
        )
        self.assertNotIn("restored the undo journal", result.stdout)
        self.assertNotIn("restored the patch worklog", result.stdout)
        self.assertIsNone(self.pinned_patches(endpoint.requests[0]))

    def test_new_clears_the_undo_journal(self):
        # /new starts the conversation over, and the journal clears with
        # the rest; the restarted transcript keeps the _undo records out
        # of a later --continue.
        workspace = self.make_workspace({"app.txt": "alpha\n"})
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "alpha\n"
            "=======\n"
            "ALPHA\n"
            ">>>>>>> REPLACE\n"
        )
        self.run_agent(
            [
                named_tool_response("search_replace", {"patch": patch}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
            full_access=True,
            cwd=workspace,
            flags=("-S", "session"),
            timeout=30,
        )
        restarted, _ = self.run_agent(
            [text_response("fresh reply")],
            "/new\n\n/undo list\n\n/exit\n\n",
            full_access=True,
            cwd=workspace,
            flags=("--continue",),
            timeout=30,
        )
        # The journal was restored on entry, /new dropped it, and the
        # same run sees the empty stack.
        self.assertIn("[context reset]", restarted.stdout)
        self.assertIn(
            "[undo] nothing to revert: no search_replace patch has been applied this session.",
            restarted.stdout,
        )
        result, _ = self.run_agent(
            [text_response("fresh reply")],
            "/undo list\n\n/exit\n\n",
            full_access=True,
            cwd=workspace,
            flags=("--continue",),
            timeout=30,
        )
        self.assertIn(
            "[undo] nothing to revert: no search_replace patch has been applied this session.",
            result.stdout,
        )
        self.assertNotIn("restored the undo journal", result.stdout)

    def test_compaction_rewrite_keeps_the_undo_records(self):
        # /compact rewrites the transcript from the live state, and the
        # journal re-logs its _undo records in the rewrite, so the folded
        # session still rebuilds the stack on --continue. Two entries,
        # because the relog order is the pin: replay appends at the
        # stack's top, so a newest-first rewrite would hand back a
        # reversed journal and bare /undo would revert the oldest patch.
        workspace = self.make_workspace({"first.txt": "one\n", "second.txt": "two\n"})
        first_patch = (
            "first.txt\n"
            "<<<<<<< SEARCH\n"
            "one\n"
            "=======\n"
            "ONE\n"
            ">>>>>>> REPLACE\n"
        )
        second_patch = (
            "second.txt\n"
            "<<<<<<< SEARCH\n"
            "two\n"
            "=======\n"
            "TWO\n"
            ">>>>>>> REPLACE\n"
        )
        self.run_agent(
            [
                named_tool_response("search_replace", {"patch": first_patch}),
                named_tool_response("search_replace", {"patch": second_patch}),
                text_response("answer-01"),
                text_response("answer-02"),
                text_response("folded undo state"),
                text_response("done"),
            ],
            "diagnose\n\nturn-02\n\n/compact\n\nturn-03\n\n/exit\n\n",
            full_access=True,
            cwd=workspace,
            flags=("-S", "session"),
            timeout=30,
        )
        records = [line for line in self.read_session(workspace) if line.get("role") == "_undo"]
        self.assertEqual(len(records), 2)
        result, _ = self.run_agent(
            [text_response("fresh reply")],
            "/undo\n\n/exit\n\n",
            full_access=True,
            cwd=workspace,
            flags=("--continue",),
            timeout=30,
        )
        self.assertIn("[session] restored the undo journal: 2 entries", result.stdout)
        self.assertIn("[undo] reverted 1 hunk in second.txt.", result.stdout)
        with open(os.path.join(workspace, "second.txt")) as handle:
            self.assertEqual(handle.read(), "two\n")
        with open(os.path.join(workspace, "first.txt")) as handle:
            self.assertEqual(handle.read(), "ONE\n")


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
