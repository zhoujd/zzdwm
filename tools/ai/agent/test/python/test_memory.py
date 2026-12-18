"""Memory tests: the memory tool, injection, /memory, the
projects read-only root. Split from test/test_agent.py."""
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
    AgentHarness, named_tool_response, text_response, ProgressTestRunner
)

class MemoryTests(AgentHarness):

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


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
