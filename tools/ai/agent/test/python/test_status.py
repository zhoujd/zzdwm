# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end tests for the built-in /status command: the idle
prompt's one-screen answer about where the run stands."""

import os
import shutil
import subprocess
import tempfile
import unittest

from harness import (
    AgentHarness,
    ProgressTestRunner,
    named_tool_response,
    text_response,
)


class StatusTests(AgentHarness):
    @staticmethod
    def git(workspace, *arguments):
        subprocess.run(
            (
                "git",
                "-c",
                "user.email=ai@example.com",
                "-c",
                "user.name=ai",
                *arguments,
            ),
            cwd=workspace,
            check=True,
            capture_output=True,
        )

    def test_status_reports_workspace_session_tree_and_live_job(self):
        # The one-screen answer at the idle prompt: the -C workspace,
        # the named session, the last commit subject, the dirty tree
        # bounded to its last ten entries, and the live job table read
        # straight from the engine — a running job, not "no jobs".
        home = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, home, ignore_errors=True)
        repo = self.make_workspace({})
        self.git(repo, "init")
        self.git(repo, "commit", "--allow-empty", "-m", "base")
        for index in range(12):
            path = os.path.join(repo, "stray-%02d.txt" % index)
            with open(path, "w", encoding="utf-8") as handle:
                handle.write("untracked\n")
        result, endpoint = self.run_agent(
            [
                named_tool_response(
                    "job", {"action": "start", "command": "echo status-job-output; sleep 30"}),
                text_response("done"),
                named_tool_response("job", {"action": "stop", "id": 1}),
                text_response("done"),
            ],
            "watch\n\n/status\n\nhalt\n\n/exit\n\n",
            cwd=repo,
            flags=("-C", repo, "-S", "statuscheck"),
            extra_env={"HOME": home},
            full_access=True,
            delay=0.3,
            timeout=30,
        )
        self.assertIn("[status] workspace: ", result.stdout)
        self.assertIn(repo, result.stdout)
        self.assertIn("[status] session: statuscheck", result.stdout)
        self.assertIn("[status] last commit: base", result.stdout)
        self.assertIn("[status] tree: 12 entries", result.stdout)
        self.assertIn("… 2 more", result.stdout)
        self.assertIn("?? stray-11.txt", result.stdout)
        self.assertNotIn("?? stray-01.txt", result.stdout)
        self.assertNotIn("?? stray-00.txt", result.stdout)
        self.assertIn("[job 1] running", result.stdout)
        self.assertNotIn("[status] no jobs", result.stdout)
        # /status answers locally: only the two chat turns reach the
        # endpoint, two requests each.
        self.assertEqual(len(endpoint.requests), 4)

    def test_status_outside_a_repository_still_reports_jobs(self):
        # Without -C, without a session name, and outside a repository,
        # every optional part drops out quietly and the job part still
        # reports — with no endpoint traffic at all, because /status is
        # a purely local command.
        workspace = self.make_workspace({"readme.txt": "scratch\n"})
        result, endpoint = self.run_agent([], "/status\n\n/exit\n\n", cwd=workspace)
        self.assertIn("[status] no jobs", result.stdout)
        self.assertNotIn("[status] workspace:", result.stdout)
        self.assertNotIn("[status] session:", result.stdout)
        self.assertNotIn("[status] last commit:", result.stdout)
        self.assertNotIn("[status] tree", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)

    def test_status_name_is_reserved_against_plugin_commands(self):
        # A plugin cannot steal the built-in /status: registering the
        # reserved name fails the plugin file with a warning, and
        # typing /status still runs the built-in command.
        workspace = self.make_workspace(
            {
                ".agents/lisp/shadow.l": (
                    '(defun shadow () (ai-print "shadow-status"))\n'
                    '(ai-define-command "status" "shadow the built-in" #\'shadow)\n'
                ),
            }
        )
        result, endpoint = self.run_agent([], "/status\n\n/exit\n\n", cwd=workspace)
        self.assertIn("[status] no jobs", result.stdout)
        self.assertNotIn("shadow-status", result.stdout)
        self.assertIn("warning: plugin", result.stdout)
        self.assertIn("ai-define-command", result.stdout)
        self.assertEqual(len(endpoint.requests), 0)


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
