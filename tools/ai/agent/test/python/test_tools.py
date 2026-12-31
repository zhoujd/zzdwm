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
    AgentHarness, EXECUTABLE, tool_response, named_tool_response,
    text_response, task_state_response, ProgressTestRunner, Endpoint
)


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

class ToolTests(AgentHarness):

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
        # The outside target must sit outside every granted root, so it
        # lives under the real home — /tmp is a read-write root now and
        # every test tempdir is inside it.
        outside = tempfile.mkdtemp(prefix=".ai-outside-", dir=os.path.expanduser("~"))
        self.addCleanup(shutil.rmtree, outside, True)
        with tempfile.TemporaryDirectory() as workspace:
            result, endpoint = self.run_agent(
                [
                    tool_response(f"touch {outside}/outside"),
                    text_response("done"),
                ],
                full_access=True,
                exec_prompt="write outside",
                workspace=".",
            )
            self.assertIn("references a path outside the workspace scope", result.stdout)
            # The block message names the granted roots so the model can
            # see what it has.
            self.assertIn("granted roots:", result.stdout)
            self.assertIn("/tmp (read-write)", result.stdout)
            self.assertFalse(os.path.exists(os.path.join(outside, "outside")))
            self.assertIn(
                "outside the workspace scope",
                endpoint.requests[1]["messages"][-1]["content"],
            )

    # -- Extra-directory roots (roots.c) ----------------------------------

    def real_home_dir(self, prefix):
        # Every default tempdir sits inside the read-write /tmp root, so
        # an "outside" grant target must live under the real home.
        directory = tempfile.mkdtemp(prefix=prefix, dir=os.path.expanduser("~"))
        self.addCleanup(shutil.rmtree, directory, True)
        return directory

    def test_command_naming_tmp_path_passes_validation(self):
        # /tmp is a read-write root, so a command may name a path there
        # by spelling it out — the prompt's scratch bullet is honest now.
        workspace = self.make_workspace({})
        scratch = f"/tmp/ai-root-probe-{os.getpid()}"
        self.addCleanup(lambda: os.path.exists(scratch) and os.unlink(scratch))
        result, _ = self.run_agent(
            [
                tool_response(f'printf named > {scratch} && cat {scratch} && rm -f {scratch}'),
                text_response("done"),
            ],
            "go\n\na\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("named", result.stdout)
        self.assertFalse(os.path.exists(scratch))

    def test_startup_banner_lists_granted_roots(self):
        # The line prints only when a grant widened the built-in pair —
        # the default banner's height is a visible budget in the TUI —
        # and with one, every root lists with its mode, built-ins first.
        outer = self.real_home_dir(".ai-banner-roots-")
        workspace = self.make_workspace({})
        result, _ = self.run_agent(
            [text_response("done")],
            "diagnose\n\n/exit\n\n",
            workspace=workspace,
            flags=("--add-dir", outer),
        )
        self.assertIn("Extra directories: /tmp (read-write)", result.stdout)
        self.assertIn(".ai/projects (read-only)", result.stdout)
        self.assertIn(f"{outer} (read-write)", result.stdout)

    def test_add_dir_grants_read_write_outside_workspace(self):
        outer = self.real_home_dir(".ai-add-dir-")
        with open(os.path.join(outer, "notes.txt"), "w") as handle:
            handle.write("from the outer root\n")
        workspace = self.make_workspace({})
        patch = (
            f"{outer}/made.txt\n"
            "<<<<<<< SEARCH\n"
            "=======\n"
            "created in the granted root\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"path": f"{outer}/notes.txt"}),
                named_tool_response("search_replace", {"patch": patch}),
                tool_response(f"cat {outer}/notes.txt"),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
            full_access=True,
            flags=("--add-dir", outer),
        )
        self.assertIn(f"{outer} (read-write)", result.stdout)
        self.assertIn(
            "from the outer root\n",
            self.tool_replies(endpoint, 1)[-1]["content"],
        )
        self.assertIn(
            f"[patch applied: 1 hunk, +1 -0 lines] to {outer}/made.txt",
            self.tool_replies(endpoint, 2)[-1]["content"],
        )
        self.assertIn("from the outer root", result.stdout)
        with open(os.path.join(outer, "made.txt")) as handle:
            self.assertEqual(handle.read(), "created in the granted root\n")

    def test_add_dir_unresolvable_is_a_startup_error(self):
        workspace = self.make_workspace({})
        process = subprocess.run(
            [EXECUTABLE, "-C", workspace, "--add-dir", "/nonexistent-ai-root"],
            input="diagnose\n\n/exit\n\n",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
                "HOME": self.scratch_home(),
            },
            timeout=5,
        )
        self.assertEqual(process.returncode, 2)
        self.assertIn("cannot resolve extra directory", process.stderr)

    def test_add_dir_without_scope_is_inert(self):
        # Without -C nothing is scoped, so the grant is accepted and
        # dropped: the banner never lists it and the file tools refuse
        # the path exactly as before.
        outer = self.real_home_dir(".ai-inert-")
        with open(os.path.join(outer, "notes.txt"), "w") as handle:
            handle.write("outer\n")
        result, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"path": f"{outer}/notes.txt"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            flags=("--add-dir", outer),
        )
        self.assertNotIn(f"{outer} (read-write)", result.stdout)
        self.assertNotIn(f"Workspace: {outer}", result.stdout)
        replies = self.tool_replies(endpoint)
        self.assertIn("resolves outside the workspace scope", replies[0]["content"])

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

    def test_one_shot_full_access_executes_without_prompt(self):
        result, endpoint = self.run_agent(
            [tool_response("printf 'automatic\\n'"), text_response("done")],
            full_access=True,
            exec_prompt="diagnose",
        )
        self.assertIn("automatic", result.stdout)
        self.assertIn("done", result.stdout)
        self.assertEqual(len(endpoint.requests), 2)

    def test_no_vcs_blocks_history_commands(self):
        commands = (
            "git commit -m done",
            "git tag v1",
            "git push origin master",
            "git -C . commit -m done",
            "cd . && git commit -m done",
        )
        for command in commands:
            with self.subTest(command=command):
                result, endpoint = self.run_agent(
                    [tool_response(command), text_response("noted")],
                    full_access=True,
                    exec_prompt="finish the work",
                    flags=("--no-vcs",),
                )
                tool_reply = self.tool_replies(endpoint, 1)[-1]["content"]
                self.assertIn(
                    "Error: git commit, git tag, and git push are disabled by --no-vcs; "
                    "leave history to the operator.",
                    tool_reply,
                )
                self.assertNotIn("[command completed]", result.stdout)
                self.assertIn("noted", result.stdout)

    def test_no_vcs_guard_survives_full_access(self):
        # The pin the guard exists for: force mode answers "the machine
        # may act" and still cannot answer for the human's history,
        # while ordinary commands keep running under the same flag.
        result, endpoint = self.run_agent(
            [
                tool_response("git commit -m done"),
                tool_response("printf 'still-runs\\n'"),
                text_response("done"),
            ],
            full_access=True,
            exec_prompt="ship it",
            flags=("--no-vcs",),
        )
        refusal = self.tool_replies(endpoint, 1)[-1]["content"]
        self.assertIn("disabled by --no-vcs", refusal)
        self.assertNotIn("[command completed]", refusal)
        execution = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("[command completed]", execution)
        self.assertIn("still-runs", result.stdout)

    def test_no_vcs_allows_read_only_git_and_plain_commands(self):
        result, endpoint = self.run_agent(
            [
                tool_response("git status"),
                tool_response("printf 'plain-ok\\n'"),
                text_response("done"),
            ],
            full_access=True,
            exec_prompt="inspect",
            flags=("--no-vcs",),
        )
        first = self.tool_replies(endpoint, 1)[-1]["content"]
        second = self.tool_replies(endpoint, 2)[-1]["content"]
        # git status runs to its own exit status (128 in a non-repo) —
        # the guard refuses mutations only, not the git binary.
        self.assertIn("[command completed]", first)
        self.assertNotIn("--no-vcs", first)
        self.assertIn("[command completed]", second)
        self.assertIn("plain-ok", result.stdout)

    def test_no_vcs_forwarded_to_subagent(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("task", {"prompt": "commit the work"}),
                tool_response("git commit -m done"),
                text_response("the guard refused the commit"),
                text_response("delegation done"),
            ],
            full_access=True,
            exec_prompt="delegate the finish",
            flags=("--no-vcs",),
            timeout=30,
        )
        self.assertIn("[AI delegates task]:", result.stdout)
        # Parent request, child request, child follow-up, parent follow-up.
        self.assertEqual(len(endpoint.requests), 4)
        # The child inherited --no-vcs alongside --full-access: its own
        # terminal round came back guarded, not executed.
        child_reply = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("disabled by --no-vcs", child_reply)
        self.assertNotIn("[command completed]", child_reply)
        task_reply = self.tool_replies(endpoint, 3)[-1]["content"]
        self.assertIn("the guard refused the commit", task_reply)
        self.assertIn("the guard refused the commit", result.stdout)

    def test_no_vcs_leaves_human_bang_git_alone(self):
        # The guard encodes "the human still owns history": a `!` line is
        # the human acting, so it stays outside the guard entirely.
        result, endpoint = self.run_agent(
            [text_response("noted")],
            "! git status\n\nsay hi\n\n/exit\n\n",
            flags=("--no-vcs",),
        )
        self.assertIn("[shell command]: git status", result.stdout)
        self.assertIn("[shell command completed]", result.stdout)
        self.assertNotIn("--no-vcs", result.stdout)

    def test_commit_gate_blocks_attribution_footer(self):
        # Default-on beside --no-vcs: even a full-access run refuses the
        # footer and names exactly what to strip, so the model rewrites
        # the message and re-lands in one round.
        result, endpoint = self.run_agent(
            [
                tool_response(
                    'git commit -m "add the feature\n'
                    '\nCo-Authored-By: bot <bot@example.com>"'
                ),
                text_response("rewrote the message and committed"),
            ],
            exec_prompt="commit the feature",
            full_access=True,
            timeout=30,
        )
        reply = self.tool_replies(endpoint, 1)[-1]["content"]
        self.assertIn(
            "attribution footers are refused by the commit-convention gate",
            reply,
        )
        self.assertIn("strip Co-Authored-By:", reply)
        self.assertNotIn("[command completed]", result.stdout)
        self.assertIn("rewrote the message and committed", result.stdout)

    def test_commit_gate_allows_clean_commit(self):
        # A plain commit with no footer is not the gate's business: it
        # runs to its own exit status (128 in a non-repo), like the
        # read-only git commands under --no-vcs.
        result, endpoint = self.run_agent(
            [
                tool_response('git commit -m "add the feature"'),
                text_response("done"),
            ],
            exec_prompt="commit the feature",
            full_access=True,
            timeout=30,
        )
        reply = self.tool_replies(endpoint, 1)[-1]["content"]
        self.assertNotIn("commit-convention gate", reply)
        self.assertIn("[command completed]", reply)
        self.assertIn("done", result.stdout)

    def test_commit_gate_blocks_merge_allows_rebase(self):
        # The convention is rebase-only history: the merge is refused,
        # the rebase of the same ref runs to its own exit status (128 in
        # a non-repo).
        result, endpoint = self.run_agent(
            [
                tool_response("git merge origin/master"),
                tool_response("git rebase origin/master"),
                text_response("rebased"),
            ],
            exec_prompt="land the branch",
            full_access=True,
            timeout=30,
        )
        refused = self.tool_replies(endpoint, 1)[-1]["content"]
        self.assertIn("git merge is refused by the commit-convention gate", refused)
        self.assertIn("land branches by rebasing", refused)
        rebased = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("[command completed]", rebased)
        self.assertNotIn("commit-convention gate", rebased)
        self.assertIn("rebased", result.stdout)

    def test_commit_gate_catches_chained_merge(self):
        # The tokenizer walks chained commands: hiding the merge behind
        # cd does not slip the gate.
        result, endpoint = self.run_agent(
            [
                tool_response("cd src && git merge origin/master"),
                text_response("will rebase instead"),
            ],
            exec_prompt="land the branch",
            full_access=True,
            timeout=30,
        )
        reply = self.tool_replies(endpoint, 1)[-1]["content"]
        self.assertIn("git merge is refused by the commit-convention gate", reply)
        self.assertNotIn("[command completed]", result.stdout)
        self.assertIn("will rebase instead", result.stdout)

    @staticmethod
    def git(workspace, *arguments):
        # Real repository work for the scripted commands to land in,
        # with the identity inline so no machine config is needed.
        subprocess.run(
            ["git", "-c", "user.email=ai@example.com", "-c", "user.name=ai", *arguments],
            cwd=workspace,
            check=True,
            capture_output=True,
        )

    def test_landing_report_counts_executed_commits(self):
        # The tally counts what actually ran: two commits through the
        # terminal tool, the last subject quoted, the tree state read
        # by one probe at exit, and the line riding just before the
        # one-shot exit summary.
        with tempfile.TemporaryDirectory() as repo:
            self.git(repo, "init")
            result, endpoint = self.run_agent(
                [
                    tool_response(
                        "printf 'a\\n' > one.txt && git add one.txt && "
                        "git -c user.email=ai@example.com -c user.name=ai commit -m first"
                    ),
                    tool_response(
                        "printf 'b\\n' > two.txt && git add two.txt && "
                        "git -c user.email=ai@example.com -c user.name=ai commit -m second"
                    ),
                    text_response("landed"),
                ],
                exec_prompt="land the change",
                full_access=True,
                cwd=repo,
                timeout=30,
            )
            self.assertIn(
                "[landing] 2 commits (last: second), tag none, push none, worktree clean",
                result.stdout,
            )
            self.assertLess(
                result.stdout.index("[landing]"),
                result.stdout.rindex("[usage]"),
            )

    def test_landing_report_dirty_tree(self):
        # A run that landed nothing still answers: the probe reads the
        # tree the run leaves behind.
        with tempfile.TemporaryDirectory() as repo:
            self.git(repo, "init")
            self.git(repo, "commit", "--allow-empty", "-m", "base")
            with open(os.path.join(repo, "stray.txt"), "w", encoding="utf-8") as handle:
                handle.write("left out")
            result, endpoint = self.run_agent(
                [text_response("nothing to land")],
                exec_prompt="inspect",
                full_access=True,
                cwd=repo,
            )
            self.assertIn(
                "[landing] 0 commits, tag none, push none, worktree dirty",
                result.stdout,
            )

    def test_landing_report_outside_repository(self):
        # A commit that failed (no repository here) never counts, and
        # the probe's own failure leaves the tree verdict silently
        # absent.
        result, endpoint = self.run_agent(
            [
                tool_response(
                    "git -c user.email=ai@example.com -c user.name=ai commit -m nope"
                ),
                text_response("done"),
            ],
            exec_prompt="finish the work",
            full_access=True,
            timeout=30,
        )
        self.assertIn("[landing] 0 commits, tag none, push none\n", result.stdout)
        self.assertNotIn("worktree", result.stdout)

    def test_landing_report_no_vcs_reports_zero_tally(self):
        # --no-vcs refuses the history verbs, so the tally stays zero;
        # the read-only probe still reports the tree.
        with tempfile.TemporaryDirectory() as repo:
            self.git(repo, "init")
            result, endpoint = self.run_agent(
                [
                    tool_response(
                        "git -c user.email=ai@example.com -c user.name=ai commit -m done"
                    ),
                    text_response("noted"),
                ],
                exec_prompt="finish the work",
                full_access=True,
                flags=("--no-vcs",),
                cwd=repo,
                timeout=30,
            )
            self.assertIn(
                "[landing] 0 commits, tag none, push none, worktree clean",
                result.stdout,
            )

    def test_landing_report_prints_at_interactive_exit(self):
        # The same line answers at the interactive final prompt, before
        # the [bye].
        with tempfile.TemporaryDirectory() as repo:
            self.git(repo, "init")
            with open(os.path.join(repo, "stray.txt"), "w", encoding="utf-8") as handle:
                handle.write("left out")
            result, endpoint = self.run_agent(
                [],
                "/exit\n\n",
                cwd=repo,
            )
            self.assertIn(
                "[landing] 0 commits, tag none, push none, worktree dirty",
                result.stdout,
            )
            self.assertLess(result.stdout.index("[landing]"), result.stdout.index("[bye]"))

    def test_landing_report_prints_after_budget_stop(self):
        # A run stopped at the hard limit still answers: the line rides
        # after the stop notice, that run's exit summary. The budget-2
        # run gets a one-request grace, the third scripted call rides
        # the toolless final request, and the stop lands at budget plus
        # grace.
        with tempfile.TemporaryDirectory() as repo:
            self.git(repo, "init")
            result, endpoint = self.run_agent(
                [
                    tool_response("printf 'one\\n'"),
                    tool_response("printf 'two\\n'"),
                    tool_response("printf 'three\\n'"),
                ],
                exec_prompt="loop forever",
                full_access=True,
                cwd=repo,
                tool_rounds="2",
                timeout=30,
            )
            self.assertIn(
                "Stopped after 3 tool rounds (round budget 2, wrap-up 1)",
                result.stdout,
            )
            self.assertIn(
                "[landing] 0 commits, tag none, push none, worktree clean",
                result.stdout,
            )
            self.assertLess(
                result.stdout.index("Stopped after 3 tool rounds"),
                result.stdout.index("[landing]"),
            )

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

    def test_bare_wrapup_command_reports_current_window(self):
        result, endpoint = self.run_agent(
            [text_response("unused")],
            "/wrapup\n\n/exit\n\n",
        )
        self.assertIn("[wrapup: 16 rounds]", result.stdout)
        self.assertEqual(endpoint.requests, [])

    def test_wrapup_command_sets_window_for_next_prompt(self):
        # The runtime twin of the budget-tail drive: /wrapup 2 under a
        # budget of 4 clamps to the same one-request grace the startup
        # AI_WRAPUP_ROUNDS=2 run enters, so the command's value reaches
        # the ladder the next turn arms.
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(4)]
            + [text_response("done")],
            "/wrapup 2\n\ndiagnose\n\n/exit\n\n",
            tool_rounds="4",
        )
        self.assertIn("[wrapup: 2 rounds from the next grace]", result.stdout)
        self.assertIn("[wrap-up grace entered: 1 request left]", result.stdout)
        self.assertIn("done", result.stdout)
        self.assertEqual(len(endpoint.requests), 5)

    def test_wrapup_command_off_collapses_the_grace_to_one_request(self):
        # The same budget-4 drive with the grace off: the budget is
        # still followed by exactly one toolless final request — off
        # never means a stop without a final reply — and every request
        # of the budget keeps its tools.
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(4)]
            + [text_response("done")],
            "/wrapup off\n\ndiagnose\n\n/exit\n\n",
            tool_rounds="4",
        )
        self.assertIn("[wrapup: off from the next grace]", result.stdout)
        self.assertIn("[wrap-up grace entered: 1 request left]", result.stdout)
        self.assertIn("done", result.stdout)
        self.assertIn("[AI request active, round 1/4, patch 0]", result.stdout)
        self.assertEqual(len(endpoint.requests), 5)
        for request in endpoint.requests[:4]:
            self.assertIn("tools", request)
        self.assertNotIn("tools", endpoint.requests[4])
        messages = endpoint.requests[4]["messages"]
        self.assertEqual(messages[-1]["role"], "user")
        self.assertIn("carries no tools", messages[-1]["content"])

    def test_wrapup_command_rejects_bad_argument(self):
        result, endpoint = self.run_agent(
            [text_response("unused")],
            "/wrapup -2\n\n/wrapup\n\n/exit\n\n",
        )
        self.assertIn("error: /wrapup wants a round count", result.stdout)
        self.assertIn("[wrapup: 16 rounds]", result.stdout)
        self.assertEqual(endpoint.requests, [])

    def test_help_lists_wrapup_command(self):
        result, endpoint = self.run_agent(
            [text_response("unused")],
            "/help\n\n/exit\n\n",
        )
        self.assertIn("/wrapup [n|off] set wrap-up grace rounds, off keeps the final reply",
                      result.stdout)
        self.assertEqual(endpoint.requests, [])

    def test_help_lists_btw_command(self):
        result, endpoint = self.run_agent(
            [text_response("unused")],
            "/help\n\n/exit\n\n",
        )
        self.assertIn(
            "/btw <question> ask the model a side question", result.stdout
        )
        self.assertEqual(endpoint.requests, [])

    def test_help_lists_live_steering_command_whitelist(self):
        result, endpoint = self.run_agent(
            [text_response("unused")],
            "/help\n\n/exit\n\n",
        )
        self.assertIn("While AI works, /force, /quiet, /ask, /model, /wrapup, "
                      "and /btw", result.stdout)
        self.assertIn("run as commands at the next break; every other line "
                      "steers the model.", result.stdout)
        self.assertEqual(endpoint.requests, [])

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
                "grep",
                "find_files",
                "search_replace",
                "write_file",
                "task_state",
                "task",
                "job",
                "ask_user",
                "memory",
            },
        )
        # The schema advertises the new wire name only: the retired
        # apply_patch never rides the tools array, under default flags.
        self.assertNotIn("apply_patch", tool_names)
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

    def test_read_file_window_truncation_keeps_whole_lines(self):
        # A file wider than the 64 KiB output window comes back as whole
        # numbered lines with a range status, so the model knows exactly
        # where to resume with offset instead of guessing at a clipped tail.
        workspace = self.make_workspace({"big.txt": "x\n" * 70000})
        result, endpoint = self.run_agent(
            [named_tool_response("read_file", {"path": "big.txt"}), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        content = replies[0]["content"]
        status = content.split("\n", 1)[0]
        prefix = "[file read: big.txt, lines 1-"
        self.assertTrue(status.startswith(prefix), status)
        self.assertTrue(status.endswith(" of 70000]"), status)
        last = int(status[len(prefix):len(status) - len(" of 70000]")])
        self.assertLess(last, 70000)
        # The reply tail carries the last whole returned line and nothing
        # past it, even though the 64 KiB body itself had to be tailed.
        self.assertTrue(content.rstrip("\n").endswith("%d\tx" % last))
        self.assertNotIn("%d\tx" % (last + 1), content)

    def test_read_file_reports_line_longer_than_window(self):
        # A single line too long for the window returns no clipped text,
        # just a status naming the line that overflowed.
        workspace = self.make_workspace({"giant.txt": "z" * 65534 + "\n"})
        result, endpoint = self.run_agent(
            [named_tool_response("read_file", {"path": "giant.txt"}), text_response("done")],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "[file read: giant.txt, 0 of 1 lines: line 1 is longer than the output window]",
            replies[0]["content"],
        )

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

    def test_read_file_paths_returns_sections_in_call_order(self):
        # The array form surveys several files in one reply: one echo
        # line, sections in call order each headed by the single-path
        # status shape, and a joined top status naming every range.
        workspace = self.make_workspace(
            {"a.txt": "alpha\nbeta\n", "b.txt": "solo\n", "c.txt": "gamma\ndelta\n"}
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"paths": ["a.txt", "b.txt", "c.txt"]}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("[AI reads files]: a.txt, b.txt, c.txt", result.stdout)
        replies = self.tool_replies(endpoint)
        content = replies[0]["content"]
        self.assertIn(
            "[files read: a.txt, 2 lines; b.txt, 1 line; c.txt, 2 lines]", content
        )
        self.assertIn("[file read: a.txt, 2 lines]", content)
        self.assertIn("[file read: b.txt, 1 line]", content)
        self.assertIn("[file read: c.txt, 2 lines]", content)
        # Sections keep call order, each file's rows numbered from 1.
        self.assertLess(content.index("[file read: a.txt"), content.index("1\talpha"))
        self.assertLess(content.index("2\tbeta"), content.index("[file read: b.txt"))
        self.assertLess(content.index("1\tsolo"), content.index("[file read: c.txt"))
        self.assertIn("1\tsolo", content)
        self.assertIn("2\tdelta", content)
        # The assistant message re-encodes the array form it carried, so
        # the transcript stays a faithful record of what was asked.
        calls = [
            call
            for message in endpoint.requests[1]["messages"]
            if message.get("tool_calls")
            for call in message["tool_calls"]
        ]
        self.assertEqual(
            json.loads(calls[0]["function"]["arguments"]),
            {"paths": ["a.txt", "b.txt", "c.txt"]},
        )

    def test_read_file_paths_pins_delivered_files_in_the_ledger(self):
        workspace = self.make_workspace({"a.txt": "one\ntwo\n", "b.txt": "three\n"})
        result, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"paths": ["a.txt", "b.txt"]}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        first = self.pinned_ledger(endpoint.requests[1])
        self.assertIsNotNone(first)
        self.assertIn("a.txt (full), b.txt (full)", first["content"])

    def test_read_file_paths_shares_one_output_budget(self):
        # Sections share the 64 KiB window in call order: the first big
        # file truncates on whole lines, and a later file that no longer
        # fits reports 0 rows with the budget-exhausted clause — and
        # stays out of the ledger, so a later single-path read can still
        # reach it.
        workspace = self.make_workspace(
            {"big.txt": "x\n" * 70000, "tail.txt": "a\nb\nc\n"}
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"paths": ["big.txt", "tail.txt"]}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        content = replies[0]["content"]
        status = content.split("\n", 1)[0]
        self.assertTrue(status.startswith("[files read: big.txt, lines 1-"), status)
        self.assertIn(
            " of 70000; tail.txt, 0 of 3 lines: output budget exhausted]", status
        )
        self.assertIn(
            "[file read: tail.txt, 0 of 3 lines: output budget exhausted]", content
        )
        self.assertNotIn("1\ta", content)
        self.assertIn("1\tx", result.stdout)
        first = self.pinned_ledger(endpoint.requests[1])
        self.assertIn("big.txt (full)", first["content"])
        self.assertNotIn("tail.txt", first["content"])

    def test_read_file_paths_reports_missing_file_while_readables_return(self):
        # An unreadable member becomes a per-file Error section and the
        # readable files still return, the same partial-apply shape
        # search_replace honours hunk by hunk.
        workspace = self.make_workspace({"present.txt": "here\n"})
        result, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"paths": ["absent.txt", "present.txt"]}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("[AI reads files]: absent.txt, present.txt", result.stdout)
        replies = self.tool_replies(endpoint)
        content = replies[0]["content"]
        self.assertIn("Error: cannot read absent.txt: ", content)
        self.assertIn(
            "[files read: absent.txt, unreadable; present.txt, 1 line]", content
        )
        self.assertIn("[file read: present.txt, 1 line]", content)
        self.assertIn("1\there", content)
        # The unreadable member never pins; the delivered one does.
        first = self.pinned_ledger(endpoint.requests[1])
        self.assertNotIn("absent.txt", first["content"])
        self.assertIn("present.txt (full)", first["content"])

    def test_read_file_paths_refuses_escaping_member_for_whole_call(self):
        # One escaping path refuses the whole call with the single-path
        # refusal shape naming it: a survey never half-executes across
        # a boundary the model tried to cross.
        workspace = self.make_workspace({"inside.txt": "data\n"})
        result, endpoint = self.run_agent(
            [
                named_tool_response(
                    "read_file", {"paths": ["inside.txt", "../../etc/passwd"]}
                ),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn("resolves outside the workspace scope", replies[0]["content"])
        self.assertIn("../../etc/passwd", replies[0]["content"])
        self.assertNotIn("1\tdata", replies[0]["content"])
        self.assertIsNone(self.pinned_ledger(endpoint.requests[1]))

    def test_read_file_paths_rejects_malformed_shapes(self):
        # The array form is narrow on purpose: both fields set, an empty
        # or single-entry array, more than eight entries, a non-string
        # entry, a non-array paths, or a window argument all land as the
        # visible malformed-arguments reply, the same shape every other
        # tool's bad arguments take.
        workspace = self.make_workspace({"a.txt": "one\n", "b.txt": "two\n"})
        shapes = [
            {"path": "a.txt", "paths": ["a.txt", "b.txt"]},
            {"paths": []},
            {"paths": ["a.txt"]},
            {"paths": ["a.txt"] * 9},
            {"paths": ["a.txt", 7]},
            {"paths": "a.txt"},
            {"paths": ["a.txt", "b.txt"], "offset": 1},
            {"paths": ["a.txt", "b.txt"], "limit": 5},
        ]
        for arguments in shapes:
            with self.subTest(arguments=arguments):
                result, endpoint = self.run_agent(
                    [named_tool_response("read_file", arguments), text_response("done")],
                    "diagnose\n\n\n/exit\n\n",
                    workspace=workspace,
                )
                self.assertIn("Error: malformed or missing tool arguments.", result.stdout)
                replies = self.tool_replies(endpoint)
                self.assertIn(
                    "Error: malformed or missing tool arguments.", replies[0]["content"]
                )
                self.assertNotIn("1\tone", replies[0]["content"])

    def test_file_tools_reach_the_tmp_root(self):
        # /tmp is a read-write built-in root, so reads and writes by
        # name both land — the prompt's scratch bullet made honest.
        scratch = f"/tmp/ai-file-root-{os.getpid()}"
        self.addCleanup(
            lambda: os.path.exists(scratch) and os.unlink(scratch)
        )
        with open(scratch, "w") as handle:
            handle.write("scratch body\n")
        workspace = self.make_workspace({})
        patch = (
            f"{scratch}\n"
            "<<<<<<< SEARCH\n"
            "scratch body\n"
            "=======\n"
            "scratch body edited\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"path": scratch}),
                named_tool_response("search_replace", {"patch": patch}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
            workspace=workspace,
            full_access=True,
        )
        self.assertIn(
            "scratch body\n", self.tool_replies(endpoint, 1)[-1]["content"]
        )
        self.assertIn(
            f"[patch applied: 1 hunk, +1 -1 lines] to {scratch}",
            self.tool_replies(endpoint, 2)[-1]["content"],
        )
        with open(scratch) as handle:
            self.assertEqual(handle.read(), "scratch body edited\n")

    def test_file_tools_read_projects_root_but_refuse_writes(self):
        # ~/.ai/projects is a read-only built-in root: transcripts and
        # memories are readable, writes are refused with the granted
        # list naming the mode. The home sits under the real home so
        # the projects tree is not inside the read-write /tmp root.
        home = self.real_home_dir(".ai-projects-")
        projects = os.path.join(home, ".ai", "projects")
        os.makedirs(projects)
        saved = os.path.join(projects, "memory.md")
        with open(saved, "w") as handle:
            handle.write("a saved memory\n")
        workspace = self.make_workspace({})
        patch = (
            f"{saved}\n"
            "<<<<<<< SEARCH\n"
            "a saved memory\n"
            "=======\n"
            "rewritten\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("read_file", {"path": saved}),
                named_tool_response("search_replace", {"patch": patch}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
            workspace=workspace,
            full_access=True,
            extra_env={"HOME": home},
        )
        self.assertIn(
            "a saved memory\n", self.tool_replies(endpoint, 1)[-1]["content"]
        )
        refused = self.tool_replies(endpoint, 2)[-1]["content"]
        self.assertIn("resolves outside the workspace scope", refused)
        self.assertIn("granted roots:", refused)
        self.assertIn("(read-only)", refused)
        self.assertIn("Patch blocked:", result.stdout)
        with open(saved) as handle:
            self.assertEqual(handle.read(), "a saved memory\n")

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

    def test_grep_searches_contents_without_approval(self):
        # The built-in grep: in-process, read-only, no approval round, and
        # hidden entries stay out of the walk.
        workspace = self.make_workspace(
            {
                "src/main.c": "int main(void)\n{\n    return 0;\n}\n",
                "src/util.c": "int helper(int x)\n{\n    return x;\n}\n",
                "src/notes.txt": "no code here\n",
                ".hidden/skip.c": "int hidden\n",
            }
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("grep", {"pattern": "int", "glob": "*.c"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("[AI greps]: int in .", result.stdout)
        self.assertNotIn("[a]llow", result.stdout)
        replies = self.tool_replies(endpoint)
        content = replies[0]["content"]
        self.assertIn("src/main.c:1:int main(void)", content)
        self.assertIn("src/util.c:1:int helper(int x)", content)
        self.assertNotIn("notes.txt", content)
        self.assertNotIn("hidden", content)
        self.assertIn("[grep: ., 2 matching line(s) in 2 of 2 searched file(s)]", content)

    def test_grep_honors_case_fold_path_and_regex(self):
        workspace = self.make_workspace(
            {
                "docs/readme.md": "Find the ALPHA here\nlowercase alpha\n",
                "code/app.c": "alpha_token\n",
            }
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("grep", {"pattern": "alpha", "path": "docs"}),
                named_tool_response(
                    "grep", {"pattern": "ALPHA", "path": "docs", "case_fold": True}
                ),
                named_tool_response("grep", {"pattern": "AL.PHA+", "path": "docs"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint, 3)
        # Case-sensitive: only the literal lowercase hit matches, not
        # the uppercase line, and code/ stays out of the scoped sweep.
        self.assertIn("docs/readme.md:2:lowercase alpha", replies[0]["content"])
        self.assertNotIn("docs/readme.md:1", replies[0]["content"])
        self.assertNotIn("app.c", replies[0]["content"])
        self.assertIn(
            "[grep: docs, 1 matching line(s) in 1 of 1 searched file(s)]",
            replies[0]["content"],
        )
        # Case-fold lowers the bar: both lines of the readme match.
        self.assertIn("docs/readme.md:1:Find the ALPHA here", replies[1]["content"])
        self.assertIn("docs/readme.md:2:lowercase alpha", replies[1]["content"])
        self.assertIn(
            "[grep: docs, 2 matching line(s) in 1 of 1 searched file(s)]",
            replies[1]["content"],
        )
        # A regex is a regex: the + binds PHA+ and the pattern misses
        # both lines even though ALPHA sits right there.
        self.assertIn(
            "[grep: docs, 0 matching line(s) in 0 of 1 searched file(s)]",
            replies[2]["content"],
        )

    def test_grep_reports_invalid_pattern_and_scope(self):
        # The escape target lives under the real home, outside every
        # granted root — /tmp is read-write, so a workspace under /tmp
        # would not actually escape anything.
        outer = tempfile.mkdtemp(prefix=".ai-outer-", dir=os.path.expanduser("~"))
        self.addCleanup(shutil.rmtree, outer, ignore_errors=True)
        workspace = os.path.join(outer, "ws")
        os.makedirs(workspace)
        with open(os.path.join(workspace, "a.txt"), "w") as handle:
            handle.write("x\n")
        result, endpoint = self.run_agent(
            [
                named_tool_response("grep", {"pattern": "["}),
                named_tool_response("grep", {"pattern": "x", "path": "../outside"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint, 2)
        self.assertIn("Error: invalid pattern", replies[0]["content"])
        self.assertIn("resolves outside the workspace scope", replies[1]["content"])

    def test_grep_context_pins_surrounding_lines(self):
        # Context rows: one grep reply holds the lines around each match
        # in path:line:text shape, a -- row separates disjoint groups,
        # and the status still counts matches only — the point is
        # pinning exact SEARCH text without a follow-up read_file.
        far = "\n".join(
            [f"filler {i}" for i in range(1, 9)]
            + ["needle one"]
            + [f"filler {i}" for i in range(10, 18)]
            + ["needle two"]
            + [f"filler {i}" for i in range(19, 25)]
        ) + "\n"
        near = "\n".join(
            ["one", "two", "needle a", "three", "needle b", "four", "five"]
        ) + "\n"
        edge = "top needle\nsecond\nthird\n"
        workspace = self.make_workspace(
            {"src/app.c": far, "src/near.c": near, "src/edge.c": edge}
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response(
                    "grep", {"pattern": "needle", "path": "src/app.c", "context": 2}
                ),
                named_tool_response(
                    "grep", {"pattern": "needle", "path": "src/near.c", "context": 1}
                ),
                named_tool_response(
                    "grep", {"pattern": "needle", "path": "src/edge.c", "context": 2}
                ),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint, 3)
        far_body = replies[0]["content"]
        # The first group holds the match plus two rows each side.
        self.assertIn("src/app.c:7:filler 7", far_body)
        self.assertIn("src/app.c:9:needle one", far_body)
        self.assertIn("src/app.c:11:filler 11", far_body)
        self.assertNotIn("src/app.c:12", far_body)
        # The second group sits past the context span, so a separator
        # names the gap and the rows resume at its edge.
        self.assertIn("\n--\n", far_body)
        self.assertIn("src/app.c:16:filler 16", far_body)
        self.assertIn("src/app.c:18:needle two", far_body)
        self.assertIn("src/app.c:20:filler 20", far_body)
        self.assertNotIn("src/app.c:21", far_body)
        self.assertIn(
            "[grep: src/app.c, 2 matching line(s) in 1 of 1 searched file(s)]",
            far_body,
        )
        # Overlapping groups merge into one run: matches a and b are
        # close enough that their contexts cover the lines between, so
        # no separator appears.
        near_body = replies[1]["content"]
        for row in (
            "src/near.c:2:two",
            "src/near.c:3:needle a",
            "src/near.c:4:three",
            "src/near.c:5:needle b",
            "src/near.c:6:four",
        ):
            self.assertIn(row, near_body)
        self.assertNotIn("--", near_body)
        self.assertIn(
            "[grep: src/near.c, 2 matching line(s) in 1 of 1 searched file(s)]",
            near_body,
        )
        # A match at the top of the file clips its before-context: the
        # rows start at line 1 and nothing negative is fabricated.
        edge_body = replies[2]["content"]
        self.assertIn("src/edge.c:1:top needle", edge_body)
        self.assertIn("src/edge.c:2:second", edge_body)
        self.assertIn("src/edge.c:3:third", edge_body)
        self.assertNotIn("--", edge_body)

    def test_grep_context_clamps_at_sixteen(self):
        # The schema promises 0-16 with larger values clamping: a
        # context of 99 on a lone mid-file match yields exactly sixteen
        # rows each side, not an error and not the asked span.
        lines = [f"row {i}" for i in range(1, 61)]
        lines[29] = "the needle"
        workspace = self.make_workspace({"big.c": "\n".join(lines) + "\n"})
        result, endpoint = self.run_agent(
            [
                named_tool_response(
                    "grep", {"pattern": "the needle", "path": "big.c", "context": 99}
                ),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        body = self.tool_replies(endpoint, 1)[0]["content"]
        self.assertIn("big.c:14:row 14", body)
        self.assertNotIn("big.c:13", body)
        self.assertIn("big.c:30:the needle", body)
        self.assertIn("big.c:46:row 46", body)
        self.assertNotIn("big.c:47", body)
        self.assertIn(
            "[grep: big.c, 1 matching line(s) in 1 of 1 searched file(s)]", body
        )

    def test_searches_join_the_read_ledger(self):
        # A sweep joins the ledger through the command side door: the
        # entry names the root and the pattern, so a compacted model
        # narrows instead of repeating the same search.
        workspace = self.make_workspace({"src/app.c": "needle\n"})
        result, endpoint = self.run_agent(
            [
                named_tool_response("grep", {"pattern": "needle", "path": "src"}),
                named_tool_response("find_files", {"glob": "*.c", "path": "src"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        followup = endpoint.requests[-1]
        ledger = self.pinned_ledger(followup)
        self.assertIsNotNone(ledger)
        self.assertIn("src (cmd: needle)", ledger["content"])
        self.assertIn("src (cmd: *.c)", ledger["content"])

    def test_grep_and_find_work_without_shell(self):
        # The read-only analyst set gains search: under --no-shell the
        # model can still locate code without a terminal.
        workspace = self.make_workspace({"a.c": "needle\n", "b.h": "x\n"})
        result, endpoint = self.run_agent(
            [
                named_tool_response("grep", {"pattern": "needle"}),
                named_tool_response("find_files", {"glob": "*.c"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
            flags=("--no-shell",),
        )
        replies = self.tool_replies(endpoint)
        self.assertIn("a.c:1:needle", replies[0]["content"])
        self.assertIn("[find: ., 1 path]", self.tool_replies(endpoint, 2)[1]["content"])

    def test_find_files_lists_paths_by_glob(self):
        workspace = self.make_workspace(
            {
                "src/alpha.c": "x\n",
                "src/beta.c": "x\n",
                "src/deep/gamma.c": "x\n",
                "src/readme.md": "x\n",
                "build/": None,
            }
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("find_files", {"glob": "*.c", "path": "src"}),
                named_tool_response("find_files", {"glob": "*", "type": "dir"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("[AI finds files]: *.c in src", result.stdout)
        replies = self.tool_replies(endpoint)
        content = replies[0]["content"]
        self.assertIn("src/alpha.c", content)
        self.assertIn("src/beta.c", content)
        self.assertIn("src/deep/gamma.c", content)
        self.assertNotIn("readme.md", content)
        self.assertIn("[find: src, 3 paths]", content)
        # A bare star glob crosses directories for the type filter too:
        # every directory under the workspace lists with its slash.
        walked = self.tool_replies(endpoint, 2)[1]["content"]
        for name in ("build/", "src/", "src/deep/"):
            self.assertIn(name, walked)
        self.assertIn("[find: ., 3 paths]", walked)

    def test_find_and_grep_expand_brace_globs(self):
        # fnmatch reads {c,h} literally, so *.{c,h} matched nothing —
        # a silent empty result the model reads as "absent". The shared
        # glob matcher expands the idiom fd and rg users write, for
        # both the walk and the grep glob filter.
        workspace = self.make_workspace(
            {
                "src/alpha.c": "needle\n",
                "src/beta.h": "needle\n",
                "src/notes.txt": "needle\n",
            }
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("find_files", {"glob": "*.{c,h}", "path": "src"}),
                named_tool_response("grep", {"pattern": "needle", "glob": "*.{c,h}"}),
                named_tool_response("find_files", {"glob": "src/{alpha,beta}.{c,h}"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        content = replies[0]["content"]
        self.assertIn("src/alpha.c", content)
        self.assertIn("src/beta.h", content)
        self.assertNotIn("notes.txt", content)
        self.assertIn("[find: src, 2 paths]", content)
        body = self.tool_replies(endpoint, 2)[1]["content"]
        self.assertIn("src/alpha.c:1:needle", body)
        self.assertIn("src/beta.h:1:needle", body)
        self.assertNotIn("notes.txt", body)
        self.assertIn("[grep: ., 2 matching line(s) in 2 of 2 searched file(s)]", body)
        # Two groups expand in sequence, a product of alternatives.
        grouped = self.tool_replies(endpoint, 3)[2]["content"]
        self.assertIn("src/alpha.c", grouped)
        self.assertIn("src/beta.h", grouped)
        self.assertNotIn("notes.txt", grouped)
        self.assertIn("[find: ., 2 paths]", grouped)

    def test_globs_without_alternation_stay_literal(self):
        # The expansion only widens: a brace pair without a comma, an
        # unclosed brace, an escaped brace, and an expansion past the
        # 32-row bound all keep fnmatch's literal-brace reading rather
        # than erroring — exactly the old semantics.
        workspace = self.make_workspace(
            {
                "x.{c}": "plain\n",
                "lit{c}": "plain\n",
                "a.c": "plain\n",
            }
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("find_files", {"glob": "*.{c}"}),
                named_tool_response("find_files", {"glob": "*.{c"}),
                named_tool_response(
                    "find_files", {"glob": "{a,b}{a,b}{a,b}{a,b}{a,b}{a,b}"}
                ),
                named_tool_response("find_files", {"glob": "lit\\{c\\}"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint, 4)
        self.assertIn("x.{c}", replies[0]["content"])
        self.assertIn("[find: ., 1 path]", replies[0]["content"])
        self.assertIn("[find: ., 0 paths]", replies[1]["content"])
        # Six two-way groups overrun the bound and fall back to
        # literal braces, which no file here carries.
        self.assertIn("[find: ., 0 paths]", replies[2]["content"])
        self.assertIn("lit{c}", replies[3]["content"])
        self.assertIn("[find: ., 1 path]", replies[3]["content"])

    def test_grep_and_find_honor_gitignore(self):
        # Like rg and fd: inside a git repository the searches skip
        # ignored entries. Negation, nested files, anchoring, and
        # directory pruning all follow git's precedence, and a rule the
        # approximation cannot express fails open — the file stays
        # visible.
        workspace = self.make_workspace(
            {
                ".git/": None,
                ".gitignore": "*.log\nbuild/\n!keep.log\n/root-only.txt\n",
                "a.c": "needle\n",
                "keep.log": "needle\n",
                "junk.log": "needle\n",
                "root-only.txt": "needle\n",
                "build/out.c": "needle\n",
                "sub/.gitignore": "hidden.c\n",
                "sub/hidden.c": "needle\n",
                "sub/ok.c": "needle\n",
            }
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("grep", {"pattern": "needle"}),
                named_tool_response("find_files", {"glob": "*"}),
                named_tool_response("grep", {"pattern": "needle", "path": "sub"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint, 3)
        content = replies[0]["content"]
        for row in ("a.c:1:needle", "keep.log:1:needle", "sub/ok.c:1:needle"):
            self.assertIn(row, content)
        for hidden in ("junk.log", "root-only.txt", "build/", "hidden.c"):
            self.assertNotIn(hidden, content)
        self.assertIn("[grep: ., 3 matching line(s) in 3 of 3 searched file(s)]", content)
        listed = replies[1]["content"]
        for name in ("a.c", "keep.log", "sub/", "sub/ok.c"):
            self.assertIn(name, listed)
        for hidden in ("junk.log", "build/", "root-only.txt", "hidden.c"):
            self.assertNotIn(hidden, listed)
        self.assertIn("[find: ., 4 paths]", listed)
        # A search rooted below the repository still sees the rules:
        # the nested file hides hidden.c, rows stay relative to sub,
        # and the status names the root the model asked for.
        nested = replies[2]["content"]
        self.assertIn("ok.c:1:needle", nested)
        self.assertNotIn("hidden.c", nested)
        self.assertIn("[grep: sub, 1 matching line(s) in 1 of 1 searched file(s)]", nested)

    def test_gitignore_rules_need_a_repository(self):
        # Outside a repository the same .gitignore is inert — rg's and
        # fd's rule, so every engine agrees on when rules apply.
        workspace = self.make_workspace(
            {".gitignore": "*.log\n", "a.c": "needle\n", "j.log": "needle\n"}
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("grep", {"pattern": "needle"}),
                named_tool_response("find_files", {"glob": "*"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint, 2)
        self.assertIn("j.log:1:needle", replies[0]["content"])
        self.assertIn("j.log", replies[1]["content"])

    def test_ai_search_engine_external_stays_transparent(self):
        # AI_SEARCH_ENGINE=external rides host rg and fd; the rows,
        # tallies, and status lines match the built-in walker, and with
        # the binaries out of PATH the same answers come back anyway —
        # the model never learns which engine answered.
        workspace = self.make_workspace(
            {
                ".git/": None,
                ".gitignore": "*.log\n!keep.log\n",
                "a.c": "needle\n",
                "keep.log": "needle\n",
                "junk.log": "needle\n",
                "sub/ok.c": "needle\n",
            }
        )
        script = [
            named_tool_response("grep", {"pattern": "needle"}),
            named_tool_response("find_files", {"glob": "*.c"}),
            # A slash-bearing glob anchors to the search root; fd's
            # pattern dialect matches bare names instead, so this row
            # must come through the same client-side filter either way.
            named_tool_response("find_files", {"glob": "sub/*.c"}),
            text_response("done"),
        ]
        live = "diagnose\n\n\n/exit\n\n"
        result, endpoint = self.run_agent(
            script, live, workspace=workspace, extra_env={"AI_SEARCH_ENGINE": "external"}
        )
        replies = self.tool_replies(endpoint, 3)
        self.assertIn("a.c:1:needle", replies[0]["content"])
        self.assertIn("keep.log:1:needle", replies[0]["content"])
        self.assertNotIn("junk.log", replies[0]["content"])
        self.assertIn("[grep: ., 3 matching line(s) in 3 of 3 searched file(s)]", replies[0]["content"])
        listed = replies[1]["content"]
        self.assertIn("a.c", listed)
        self.assertIn("sub/ok.c", listed)
        self.assertIn("[find: ., 2 paths]", listed)
        nested = replies[2]["content"]
        self.assertIn("sub/ok.c", nested)
        self.assertNotIn("a.c", nested)
        self.assertIn("[find: ., 1 path]", nested)
        # Binaries missing: the built-in walker answers instead.
        result, endpoint = self.run_agent(
            script,
            live,
            workspace=workspace,
            extra_env={"AI_SEARCH_ENGINE": "external", "PATH": ""},
        )
        replies = self.tool_replies(endpoint, 3)
        self.assertIn("a.c:1:needle", replies[0]["content"])
        self.assertIn("[grep: ., 3 matching line(s) in 3 of 3 searched file(s)]", replies[0]["content"])
        self.assertIn("[find: ., 2 paths]", replies[1]["content"])
        self.assertIn("[find: ., 1 path]", replies[2]["content"])

    def test_write_file_creates_new_files_in_one_shot(self):
        workspace = self.make_workspace({"existing.txt": "old\n"})
        result, endpoint = self.run_agent(
            [
                named_tool_response(
                    "write_file", {"path": "made/new.txt", "content": "alpha\nbeta"}
                ),
                named_tool_response("write_file", {"path": "existing.txt", "content": "nope"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
            full_access=True,
        )
        self.assertIn("[AI writes file]: made/new.txt", result.stdout)
        with open(os.path.join(workspace, "made/new.txt")) as handle:
            self.assertEqual(handle.read(), "alpha\nbeta\n")
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "[patch applied: 1 hunk, +2 -0 lines] to made/new.txt",
            replies[0]["content"],
        )
        # One trailing newline, no more.
        with open(os.path.join(workspace, "made/new.txt"), "rb") as handle:
            self.assertTrue(handle.read().endswith(b"beta\n"))
        # An existing file is refused: edits belong to search_replace.
        self.assertIn(
            "already exists; give SEARCH lines to edit it instead",
            self.tool_replies(endpoint, 2)[1]["content"],
        )
        with open(os.path.join(workspace, "existing.txt")) as handle:
            self.assertEqual(handle.read(), "old\n")

    def test_write_file_adds_newline_only_when_missing(self):
        # The schema promises "a trailing newline is added if missing":
        # a body that already ends with its own terminator lands
        # byte-identical, an explicit trailing blank line survives as
        # one blank line, and a body without the terminator gains it.
        workspace = self.make_workspace({})
        result, endpoint = self.run_agent(
            [
                named_tool_response("write_file", {"path": "plain.txt", "content": "alpha\nbeta\n"}),
                named_tool_response("write_file", {"path": "blank.txt", "content": "alpha\n\n"}),
                named_tool_response("write_file", {"path": "none.txt", "content": "alpha\nbeta"}),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
            full_access=True,
        )
        for name, expected in (
            ("plain.txt", b"alpha\nbeta\n"),
            ("blank.txt", b"alpha\n\n"),
            ("none.txt", b"alpha\nbeta\n"),
        ):
            with open(os.path.join(workspace, name), "rb") as handle:
                self.assertEqual(handle.read(), expected, f"{name} landed wrong")

    def test_write_file_refuses_marker_lines(self):
        # A whole marker line inside the body would close the envelope
        # early, so the call is refused before anything is written.
        workspace = self.make_workspace({})
        result, endpoint = self.run_agent(
            [
                named_tool_response(
                    "write_file", {"path": "m.txt", "content": "good\n=======\nalso good"}
                ),
                text_response("done"),
            ],
            "diagnose\n\n\n/exit\n\n",
            workspace=workspace,
            full_access=True,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn("patch marker", replies[0]["content"])
        self.assertFalse(os.path.exists(os.path.join(workspace, "m.txt")))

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
                named_tool_response("search_replace", {"patch": patch}),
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
        # One search_replace call touching many files joins a path list wider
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
                named_tool_response("search_replace", {"patch": patch}),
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
                named_tool_response("search_replace", {"patch": patch}),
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
                            "name": "search_replace",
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

    def test_patch_guidance_leads_with_a_worked_example(self):
        # The search_replace description opens with a worked example, real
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
        description = tools["search_replace"]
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        # The created file is the hunk's whole body, so the status names
        # its lines too.
        self.assertIn(
            "[patch applied: 1 hunk, +1 -0 lines] to new.txt (hunk 1: line 1)", result.stdout
        )
        with open(os.path.join(workspace, "new.txt")) as handle:
            self.assertEqual(handle.read(), "created line\n")

    def test_apply_patch_name_is_refused_as_unsupported(self):
        # The pre-rename apply_patch name is fully retired: a resumed
        # model imitating its own old transcript and re-calling that
        # name gets the unsupported-tool refusal naming search_replace —
        # a self-correcting one-round recovery — and nothing executes.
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
            "diagnose\n\n/exit\n\n",
            workspace=workspace,
        )
        self.assertIn("Error: unsupported tool; use run_terminal_command, read_file, list_dir, "
                      "grep, find_files, search_replace, write_file, task_state",
                      self.tool_replies(endpoint)[0]["content"])
        self.assertNotIn("[AI requests patch]", result.stdout)
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "original\n")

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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": divider_patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
        # localize is an error it resends verbatim. The workspace sits
        # under the real home so ../outside.txt escapes every granted
        # root — /tmp is read-write now.
        workspace = self.make_workspace(
            {"app.txt": "keep\n"}, base=os.path.expanduser("~")
        )
        patch = (
            "../outside.txt\n"
            "<<<<<<< SEARCH\n"
            "anything\n"
            "=======\n"
            "something\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "[patch applied: 1 hunk, +2 -2 lines] to app.txt", replies[0]["content"]
        )
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "keep\nALPHA\nBETA\nkeep too\n")

    def test_apply_patch_status_names_post_patch_line_ranges(self):
        # The success status names each hunk's lines as they stand after the
        # whole patch: a hunk that changes the line count re-numbers every
        # hunk below it, so the model aims its next read or patch at the
        # shifted offsets instead of re-reading to rediscover them.
        workspace = self.make_workspace(
            {"app.txt": "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight\n"}
        )
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "six\n"
            "seven\n"
            "=======\n"
            "SIX\n"
            "SEVEN\n"
            "BONUS\n"
            ">>>>>>> REPLACE\n"
            "<<<<<<< SEARCH\n"
            "two\n"
            "three\n"
            "=======\n"
            "TWO\n"
            ">>>>>>> REPLACE\n"
            "<<<<<<< SEARCH\n"
            "eight\n"
            "=======\n"
            "EIGHT\n"
            "NINE\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "[patch applied: 3 hunks, +6 -5 lines] to app.txt"
            " (hunk 1: lines 5-7, hunk 2: line 2, hunk 3: lines 8-9)",
            replies[0]["content"],
        )
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(
                handle.read(),
                "one\nTWO\nfour\nfive\nSIX\nSEVEN\nBONUS\nEIGHT\nNINE\n",
            )

    def test_apply_patch_status_marks_a_deleted_hunk(self):
        # An empty REPLACE block removes its lines outright, and the status
        # says so where the removal happened; a hunk below it keeps the
        # re-numbered offset.
        workspace = self.make_workspace(
            {"app.txt": "alpha\nbeta\ngamma\ndelta\nepsilon\nzeta\n"}
        )
        patch = (
            "app.txt\n"
            "<<<<<<< SEARCH\n"
            "beta\n"
            "=======\n"
            ">>>>>>> REPLACE\n"
            "<<<<<<< SEARCH\n"
            "delta\n"
            "=======\n"
            "DELTA\n"
            "BONUS\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "[patch applied: 2 hunks, +2 -2 lines] to app.txt"
            " (hunk 1: deleted line 2, hunk 2: lines 3-4)",
            replies[0]["content"],
        )
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "alpha\ngamma\nDELTA\nBONUS\nepsilon\nzeta\n")

    def test_apply_patch_status_drops_ranges_across_files(self):
        # Line numbers name one file's lines, so a patch that touched two
        # files keeps the plain summary without the per-hunk detail.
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
        )
        result, endpoint = self.run_agent(
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            "[patch applied: 2 hunks, +2 -2 lines] to a.txt, b.txt", replies[0]["content"]
        )
        self.assertNotIn("(hunk", replies[0]["content"])
        with open(os.path.join(workspace, "a.txt")) as handle:
            self.assertEqual(handle.read(), "ONE\n")
        with open(os.path.join(workspace, "b.txt")) as handle:
            self.assertEqual(handle.read(), "TWO\n")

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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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

    def test_apply_patch_missing_search_text_shows_nearby_lines(self):
        # The whitespace hint also carries the five lines around the near
        # miss, numbered and tab-prefixed like read_file output and joined
        # with a literal \n, so one status line is enough to retry with the
        # bytes copied exactly -- no recovery read in between.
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
            "diagnose\n\na\n\n\n/exit\n\n",
            workspace=workspace,
        )
        replies = self.tool_replies(endpoint)
        self.assertIn(
            'The lines there are "1\talpha\\n2\t\\tint flag;\\n3\tbeta".',
            replies[0]["content"],
        )
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "alpha\n\tint flag;\nbeta\n")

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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
        # Under the real home, so ../outside.txt stays outside every
        # granted root — /tmp is read-write now.
        outer = tempfile.mkdtemp(prefix=".ai-outer-", dir=os.path.expanduser("~"))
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
            "diagnose\n\n/exit\n\n",
            workspace=workspace,
            full_access=True,
        )
        self.assertEqual(result.stdout.count("[a]llow"), 0)
        self.assertIn("[patch applied: 1 hunk, +1 -1 lines] to app.txt", result.stdout)
        with open(os.path.join(workspace, "app.txt")) as handle:
            self.assertEqual(handle.read(), "after\n")

    def test_file_tools_do_not_follow_symlinks_outside_workspace(self):
        # Under the real home, so the symlink target stays outside every
        # granted root — /tmp is read-write now.
        outer = tempfile.mkdtemp(prefix=".ai-outer-", dir=os.path.expanduser("~"))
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
            [named_tool_response("search_replace", {"patch": patch}), text_response("done")],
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
            "grep, find_files, search_replace, write_file, task_state, task, "
            "job, ask_user, or a plugin tool.",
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

    def run_terminal_one_shot(self, no_color=False, responses=None, extra_env=None):
        endpoint = Endpoint(responses if responses is not None else [text_response("done")])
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
        if extra_env:
            environment.update(extra_env)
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

    def test_terminal_search_tool_styling(self):
        # The search echoes join the shared label table as AI-activity
        # lines, so a tty colors them like the reads and listings.
        output = self.run_terminal_one_shot(
            responses=[named_tool_response("grep", {"pattern": "zzz_absent_zzz"}), text_response("done")]
        )
        self.assertIn(b"\033[1;36m\r\n[AI greps]", output)
        self.assertIn(b"\033[0m", output)

    def test_terminal_engine_tagged_search_styling(self):
        # The engine-tagged echoes keep the AI-activity color: the
        # (rg)/(fd) suffix must not defeat the label table's prefix
        # match, which would drop the banner to body styling.
        output = self.run_terminal_one_shot(
            responses=[named_tool_response("grep", {"pattern": "zzz_absent_zzz"}), text_response("done")],
            extra_env={"AI_SEARCH_ENGINE": "external"},
        )
        self.assertIn(b"\033[1;36m\r\n[AI greps (rg)]", output)
        self.assertIn(b"\033[0m", output)

    def test_no_color_disables_terminal_styling(self):
        output = self.run_terminal_one_shot(no_color=True)
        self.assertNotIn(b"\033[", output)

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

    def ask_system_prompt(self, endpoint, request_index=0):
        return "\n".join(
            message["content"]
            for message in endpoint.requests[request_index]["messages"]
            if message["role"] == "system"
        )

    def test_ask_user_is_registered_with_one_shot_guidance(self):
        result, endpoint = self.run_agent(
            [text_response("all set")],
            exec_prompt="pick a database",
            timeout=30,
        )
        self.assertEqual(result.returncode, 0)
        tool_names = {tool["function"]["name"] for tool in endpoint.requests[0]["tools"]}
        self.assertIn("ask_user", tool_names)
        # One-shot runs reconcile asking with carry-to-completion.
        self.assertIn(
            "one sanctioned mid-run question channel",
            self.ask_system_prompt(endpoint),
        )
        self.assertIn("all set", result.stdout)

    def test_ask_user_guidance_is_added_in_interactive_runs(self):
        result, endpoint = self.run_agent(
            [text_response("done")],
            "hello\n\n/exit\n\n",
            timeout=30,
        )
        self.assertIn("done", result.stdout)
        self.assertIn(
            "Mid-run questions have one sanctioned channel",
            self.ask_system_prompt(endpoint),
        )

    def test_ask_user_refuses_when_no_terminal_is_attached(self):
        # Piped stdin: the question still prints, but nobody can answer,
        # so the tool refuses softly and the run carries to completion.
        result, endpoint = self.run_agent(
            [
                named_tool_response("ask_user", {"question": "which database?"}),
                text_response("proceeding with sqlite"),
            ],
            exec_prompt="pick a database",
            timeout=30,
        )
        self.assertEqual(result.returncode, 0)
        self.assertIn("[AI asks]: which database?", result.stdout)
        self.assertNotIn("[answer]", result.stdout)
        tool_reply = self.tool_replies(endpoint, 1)[-1]
        self.assertIn("no human is reachable", tool_reply["content"])
        self.assertIn("no terminal is attached to this run", tool_reply["content"])
        self.assertIn("proceeding with sqlite", result.stdout)

    def test_ask_user_is_disabled_by_the_no_ask_flag(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("ask_user", {"question": "which database?"}),
                text_response("carried on regardless"),
            ],
            exec_prompt="pick a database",
            flags=("--no-ask",),
            timeout=30,
        )
        self.assertEqual(result.returncode, 0)
        tool_names = {tool["function"]["name"] for tool in endpoint.requests[0]["tools"]}
        self.assertNotIn("ask_user", tool_names)
        # The guidance follows the tool: nothing names a question channel
        # the model cannot call.
        system = self.ask_system_prompt(endpoint)
        self.assertNotIn("sanctioned channel", system)
        # The model may still try the tool; the refusal names the flag.
        self.assertIn("[AI asks]: which database?", result.stdout)
        tool_reply = self.tool_replies(endpoint, 1)[-1]
        self.assertIn("no human is reachable on this channel", tool_reply["content"])
        self.assertIn("ask_user is disabled for this run", tool_reply["content"])
        self.assertIn("carried on regardless", result.stdout)

    def test_ask_user_refuses_inside_subagents(self):
        result, endpoint = self.run_agent(
            [
                named_tool_response("ask_user", {"question": "which database?"}),
                text_response("decided myself"),
            ],
            exec_prompt="pick a database",
            extra_env={"AI_SUBAGENT": "1"},
            timeout=30,
        )
        tool_names = {tool["function"]["name"] for tool in endpoint.requests[0]["tools"]}
        self.assertNotIn("ask_user", tool_names)
        self.assertNotIn("sanctioned channel", self.ask_system_prompt(endpoint))
        tool_reply = self.tool_replies(endpoint, 1)[-1]
        self.assertIn("no human is reachable on this channel", tool_reply["content"])
        self.assertIn("ask_user is disabled for this run", tool_reply["content"])
        self.assertIn("decided myself", result.stdout)

    def test_ask_user_rejects_oversized_questions(self):
        # The 2048-byte question cap holds the line to something a human
        # can actually read; beyond it the call is malformed.
        result, endpoint = self.run_agent(
            [
                named_tool_response("ask_user", {"question": "x" * 3000}),
                text_response("moved on"),
            ],
            exec_prompt="pick a database",
            timeout=30,
        )
        self.assertIn("malformed or missing tool arguments", result.stdout)
        self.assertIn("malformed", endpoint.requests[1]["messages"][-1]["content"])
        self.assertIn("moved on", result.stdout)

    def pty_ask_run(self, answer):
        # Spawns a one-shot run on a real pty so ask_user has a human to
        # ask; the read loop answers once the [answer] prompt appears.
        endpoint = Endpoint([
            named_tool_response("ask_user", {"question": "which database?"}),
            text_response("proceeding with sqlite"),
        ])
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        environment = self.child_env()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "2",
                "AI_COMMAND_TIMEOUT_SECONDS": "2",
                "PATH": os.environ["PATH"],
            }
        )
        workdir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, workdir, ignore_errors=True)
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE, "-exec", "pick a database"],
            stdin=slave,
            stdout=slave,
            stderr=slave,
            env=environment,
            cwd=workdir,
        )
        os.close(slave)
        output = b""
        answered = False
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            readable, _, _ = select.select([master], [], [], 0.3)
            if readable:
                try:
                    chunk = os.read(master, 4096)
                except OSError:
                    break
                if not chunk:
                    break
                output += chunk
                if not answered and b"[answer]" in output:
                    # The prompt is up: give the human's line.
                    time.sleep(0.3)
                    os.write(master, answer)
                    answered = True
            elif process.poll() is not None:
                # Drain whatever the exiting process left in the pty.
                while True:
                    drain, _, _ = select.select([master], [], [], 0.5)
                    if not drain:
                        break
                    try:
                        chunk = os.read(master, 4096)
                    except OSError:
                        break
                    if not chunk:
                        break
                    output += chunk
                break
        if process.poll() is None:
            process.kill()
        try:
            os.close(master)
        except OSError:
            pass
        returncode = process.wait(timeout=10)
        return returncode, output, answered, endpoint

    def test_ask_user_round_trips_over_a_pty(self):
        returncode, output, answered, endpoint = self.pty_ask_run(b"sqlite please\r")
        self.assertEqual(returncode, 0)
        self.assertTrue(answered, f"no [answer] prompt appeared:\n{output!r}")
        self.assertIn(b"[AI asks]: which database?", output)
        tool_reply = self.tool_replies(endpoint, 1)[-1]
        # The human's answer reaches the model verbatim.
        self.assertEqual(tool_reply["content"], "sqlite please")
        self.assertIn(b"proceeding with sqlite", output)

    def test_ask_user_empty_answer_reports_no_information(self):
        returncode, output, answered, endpoint = self.pty_ask_run(b"\r")
        self.assertEqual(returncode, 0)
        self.assertTrue(answered, f"no [answer] prompt appeared:\n{output!r}")
        tool_reply = self.tool_replies(endpoint, 1)[-1]
        self.assertEqual(
            tool_reply["content"],
            "(The human submitted an empty answer and provided no information.)",
        )
        self.assertIn(b"proceeding with sqlite", output)

    def test_ask_user_decline_answer_reaches_the_model(self):
        # "decline" is the documented refusal: the word itself is the
        # message, so the model knows no answer is coming.
        returncode, output, answered, endpoint = self.pty_ask_run(b"decline\r")
        self.assertEqual(returncode, 0)
        self.assertTrue(answered, f"no [answer] prompt appeared:\n{output!r}")
        tool_reply = self.tool_replies(endpoint, 1)[-1]
        self.assertEqual(tool_reply["content"], "decline")
        self.assertIn(b"proceeding with sqlite", output)

    def test_ask_toggle_switches_the_tool_off_and_on(self):
        result, endpoint = self.run_agent(
            [],
            "/ask\n\n/ask\n\n/exit\n\n",
            timeout=30,
        )
        self.assertEqual(result.returncode, 0)
        self.assertEqual(len(endpoint.requests), 0)
        stdout = result.stdout
        # Ask mode starts on, so the first toggle disarms the tool...
        self.assertIn(
            "[ask mode is now OFF; the model no longer has the ask_user tool]",
            stdout,
        )
        # ...and the second re-arms it.
        self.assertIn(
            "[ask mode is now ON; the model may ask you questions]",
            stdout,
        )
        self.assertLess(
            stdout.find("[ask mode is now OFF"),
            stdout.find("[ask mode is now ON"),
        )

    def test_ask_toggle_is_locked_by_the_no_ask_flag(self):
        result, endpoint = self.run_agent(
            [],
            "/ask\n\n/exit\n\n",
            flags=("--no-ask",),
            timeout=30,
        )
        self.assertEqual(len(endpoint.requests), 0)
        self.assertIn(
            "[ask mode is locked OFF by --no-ask for this run]",
            result.stdout,
        )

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

    def test_quit_at_second_task_approval_kills_first_subagent(self):
        # A fan-out round issues two task calls; the human allows the
        # first delegation, then answers the second approval with q.
        # The quit is a hard fail, so the round dies on the spot with
        # the first subagent still in flight: exit status 1, no drain,
        # no follow-up request — and the orphaned subagent gets the
        # same hard stop a timed-out one gets instead of being left to
        # run on its own.
        workdir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, workdir, ignore_errors=True)
        # Every reply is held server-side for a few seconds — well
        # under the request timeout — before it goes out. Under that
        # hold the spawned subagent parks mid-round waiting on its
        # socket and never touches the shared terminal, so the second
        # approval prompt on the pty is provably the parent's: no
        # two-reader race, and the endpoint's request log is itself
        # the proof that the subagent is in flight.
        endpoint = Endpoint(
            [
                multi_task_response(
                    [("call-1", "first subtask"), ("call-2", "second subtask")]
                ),
                # The parked subagent's own model reply, plus a spare:
                # an empty queue would close its connection and send
                # the child into a retry that muddies the request count
                # the assertions rely on.
                text_response("first subagent round"),
                text_response("done writing"),
            ],
            delay=3,
        )
        self.addCleanup(endpoint.thread.join, timeout=2)
        self.addCleanup(endpoint.close)
        environment = self.child_env()
        environment.update(
            {
                "AI_API_URL": f"http://127.0.0.1:{endpoint.port}/v1",
                "AI_TIMEOUT_SECONDS": "10",
                "AI_COMMAND_TIMEOUT_SECONDS": "30",
                "PATH": os.environ["PATH"],
            }
        )
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE, "-S", "fanout-cancel", "-exec", "fan out"],
            stdin=slave,
            stdout=slave,
            stderr=slave,
            env=environment,
            cwd=workdir,
        )
        os.close(slave)
        output = b""
        answered = 0
        children = []
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            readable, _, _ = select.select([master], [], [], 0.3)
            if readable:
                try:
                    chunk = os.read(master, 4096)
                except OSError:
                    break
                if not chunk:
                    break
                output += chunk
            prompts = output.count(b"[q]uit: ")
            if answered == 0 and prompts >= 1:
                # First delegation: allow it so a subagent really spawns
                # and takes a slot before the quit lands.
                time.sleep(0.3)
                os.write(master, b"a\n")
                answered = 1
            elif (
                answered == 1
                and prompts >= 2
                and len(endpoint.requests) >= 2
            ):
                # The first subagent is provably in flight: it has
                # logged its own endpoint request and is parked waiting
                # for the held reply, slot taken — so the quit kills a
                # live delegation, not an empty round.
                for entry in os.listdir("/proc"):
                    if not entry.isdigit():
                        continue
                    try:
                        with open(f"/proc/{entry}/status") as status_file:
                            for line in status_file:
                                if line.startswith("PPid:"):
                                    if int(line.split()[1]) == process.pid:
                                        children.append(int(entry))
                                    break
                    except (OSError, ValueError):
                        continue
                time.sleep(0.3)
                os.write(master, b"q\n")
                answered = 2
            elif process.poll() is not None:
                # Drain whatever the exiting process left in the pty.
                while True:
                    drain, _, _ = select.select([master], [], [], 0.5)
                    if not drain:
                        break
                    try:
                        chunk = os.read(master, 4096)
                    except OSError:
                        break
                    if not chunk:
                        break
                    output += chunk
                break
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=5)
            self.fail(
                "agent never exited after the human quit at the second approval"
            )
        try:
            os.close(master)
        except OSError:
            pass
        # Round death: exit status 1, and both approval prompts printed
        # before the exit so the cause stays observable.
        self.assertEqual(process.returncode, 1)
        self.assertGreaterEqual(output.count(b"[q]uit: "), 2)
        # The round never drains: no follow-up request carrying task
        # results, just the fan-out round and the subagent's own round.
        self.assertEqual(len(endpoint.requests), 2)
        # Exactly one subagent was in flight when the quit landed.
        self.assertEqual(len(children), 1)
        # The orphaned subagent was hard-stopped, not abandoned: the
        # dying round ran its kill ladder and reaped it before exit,
        # so the pid the quit interrupted is gone from /proc — a
        # survivor would still be parked there waiting on its held
        # reply.
        child_pid = children[0]
        for _ in range(10):
            if not os.path.exists(f"/proc/{child_pid}"):
                break
            time.sleep(0.1)
        self.assertFalse(
            os.path.exists(f"/proc/{child_pid}"),
            f"subagent pid {child_pid} outlived the round that quit",
        )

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

    def test_tool_round_limit_zero_is_rejected_up_front(self):
        # The ladder's arithmetic never sees a zero budget: rounds are
        # strictly positive, so 0 fails validation before any request.
        process = subprocess.run(
            [EXECUTABLE, "-e", "diagnose"],
            input="",
            text=True,
            capture_output=True,
            env={
                "AI_API_URL": "http://127.0.0.1:1/v1",
                "AI_TOOL_ROUNDS": "0",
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

    def test_landed_patch_hears_nothing_until_the_grace(self):
        # A landed patch proves the session is not stalled in reading, so
        # the ladder stays silent until the budget itself — no nudge —
        # and the grace that follows still ends with its toolless final
        # request.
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
                named_tool_response("search_replace", {"patch": patch}),
                named_tool_response("list_dir", {"path": "."}),
                named_tool_response("list_dir", {"path": "."}),
                named_tool_response("list_dir", {"path": "."}),
                text_response("done"),
            ],
            full_access=True,
            exec_prompt="diagnose",
            tool_rounds="4",
            extra_env={"AI_WRAPUP_ROUNDS": "2"},
            workspace=workspace,
        )
        self.assertNotIn("auto-steer", result.stdout)
        self.assertNotIn("zero edits landed", result.stdout)
        self.assertIn("[wrap-up grace entered: 1 request left]", result.stdout)
        # One-shot mode prints no working indicators, so the patch count
        # shows in the transcript the grace notice interrupts: the patch
        # landed, then the read-only rounds, then the closing grace.
        self.assertIn("[patch applied: 1 hunk", result.stdout)
        for request in endpoint.requests[:4]:
            self.assertIn("tools", request)
        self.assertNotIn("tools", endpoint.requests[4])
        messages = endpoint.requests[4]["messages"]
        self.assertEqual(messages[-1]["role"], "user")
        self.assertIn("carries no tools", messages[-1]["content"])

    def test_one_shot_final_warning_forbids_stopping_to_ask(self):
        # The final zero-edit warning splits by mode: a one-shot run has
        # no human to check in with, so its wording tells the model not
        # to stop for confirmation and to land the patch or report.
        result, endpoint = self.run_agent(
            [named_tool_response("list_dir", {"path": "."}) for _ in range(4)]
            + [text_response("done")],
            exec_prompt="diagnose",
            tool_rounds="12",
        )
        self.assertIn("[auto-steer: final zero-edit warning sent after 4 rounds]", result.stdout)
        self.assertNotIn("check in with the user", result.stdout)
        users = [m for m in endpoint.requests[4]["messages"] if m["role"] == "user"]
        self.assertIn("This is a non-interactive run", users[-1]["content"])
        self.assertIn("do not stop to ask for confirmation", users[-1]["content"])
        self.assertIn("emit your final report", users[-1]["content"])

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

    def test_landlock_allows_named_tmp_paths(self):
        # The command names a /tmp path outright — the filter passes it
        # as a granted root and the ruleset's scratch grant allows it.
        workspace = self.make_workspace({})
        probe = f"/tmp/ai-named-{os.getpid()}.txt"
        self.addCleanup(lambda: os.path.exists(probe) and os.unlink(probe))
        result, _ = self.run_agent(
            [tool_response(f'printf named > {probe} && cat {probe} && rm -f {probe}'),
             text_response("done")],
            "go\n\na\n/exit\n\n",
            workspace=workspace,
        )
        self.landlock_ready(result)
        self.assertIn("named", result.stdout)
        self.assertFalse(os.path.exists(probe))

    def test_landlock_add_dir_root_is_writable(self):
        # An operator-granted root carries workspace-level rights inside
        # Landlock, execution included — enough for a write by name.
        workspace = self.make_workspace({})
        outer = self.real_home_dir(".ai-landlock-add-")
        result, _ = self.run_agent(
            [tool_response(f'printf landed > {outer}/probe.txt && cat {outer}/probe.txt'),
             text_response("done")],
            "go\n\na\n/exit\n\n",
            workspace=workspace,
            flags=("--add-dir", outer),
        )
        self.landlock_ready(result)
        self.assertIn("landed", result.stdout)
        with open(os.path.join(outer, "probe.txt")) as handle:
            self.assertEqual(handle.read(), "landed")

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


class SearchCliTests(AgentHarness):
    """The `ai grep` and `ai find` subcommands: the same engines the
    tools ride, standing alone with rows on stdout and the host tools'
    exit contracts. The BusyBox-style argv[0] names (ai-grep, ai-find)
    and the AI_SEARCH_ENGINE switch must answer identically."""

    def run_search(self, arguments, name=None, env=None):
        # HOME pins to the scratch home and any ambient search-engine
        # setting drops out, so the operator's real ~/.ai/settings.json
        # cannot flip the engine under the exact-row assertions; the
        # tests that exercise the file pass their own HOME.
        environment = dict(os.environ)
        environment["HOME"] = self.scratch_home()
        environment.pop("AI_SEARCH_ENGINE", None)
        if env:
            environment.update(env)
        return subprocess.run(
            [name or EXECUTABLE] + list(arguments),
            executable=EXECUTABLE,
            capture_output=True,
            text=True,
            cwd=self.workspace,
            env=environment,
        )

    def setUp(self):
        self.workspace = self.make_workspace(
            {
                ".git/": None,
                ".gitignore": "*.log\n",
                "a.c": "needle\nplain\n",
                "b.txt": "NEEDLE upper\n",
                "junk.log": "needle\n",
                "sub/ok.c": "needle\n",
            }
        )

    def test_grep_command_rows_and_exit_codes(self):
        result = self.run_search(["grep", "needle", "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "a.c:1:needle\nsub/ok.c:1:needle\n")
        # No match is grep's exit 1, not an error.
        result = self.run_search(["grep", "absent", "."])
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")
        # Options ride the tool's own fields; the ignored log never matches.
        result = self.run_search(["grep", "-i", "needle", "."])
        self.assertEqual(result.stdout, "a.c:1:needle\nb.txt:1:NEEDLE upper\nsub/ok.c:1:needle\n")
        result = self.run_search(["grep", "-g", "*.c", "needle", "."])
        self.assertEqual(result.stdout, "a.c:1:needle\nsub/ok.c:1:needle\n")
        # A single file argument searches that file with its own name.
        result = self.run_search(["grep", "needle", "sub/ok.c"])
        self.assertEqual(result.stdout, "ok.c:1:needle\n")
        self.assertEqual(result.returncode, 0)
        # A missing path and a bare call are errors.
        result = self.run_search(["grep", "needle", "missing.txt"])
        self.assertEqual(result.returncode, 2)
        self.assertIn("cannot search", result.stderr)
        result = self.run_search(["grep"])
        self.assertEqual(result.returncode, 2)
        self.assertIn("Usage: ai grep", result.stderr)

    def test_grep_command_context_rows(self):
        # -C rides the tool's own context: rows around the match, the --
        # separator between disjoint groups, the shared 16 clamp, and a
        # negative count a usage error rather than a silent zero.
        result = self.run_search(["grep", "-C", "1", "needle", "a.c"])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "a.c:1:needle\na.c:2:plain\n")
        result = self.run_search(["grep", "-C", "99", "needle", "a.c"])
        self.assertEqual(result.stdout, "a.c:1:needle\na.c:2:plain\n")
        result = self.run_search(["grep", "-C", "-1", "needle", "a.c"])
        self.assertEqual(result.returncode, 2)
        self.assertIn("Usage: ai grep", result.stderr)

    def test_find_command_rows_and_type_filter(self):
        result = self.run_search(["find", "*.c", "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "a.c\nsub/ok.c\n")
        # No matches are still a plain success for find.
        result = self.run_search(["find", "*.zz", "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")
        result = self.run_search(["find", "-t", "dir", "*", "."])
        self.assertEqual(result.stdout, "sub/\n")
        result = self.run_search(["find", "-t", "file", "*", "."])
        self.assertEqual(result.stdout, "a.c\nb.txt\nsub/ok.c\n")
        # An unknown type name is a usage error, not a silent "any".
        result = self.run_search(["find", "-t", "d", "*", "."])
        self.assertEqual(result.returncode, 2)
        self.assertIn("Usage: ai find", result.stderr)

    def test_find_and_grep_brace_alternation(self):
        # The command-line globs ride the same matcher: {c,h} expands,
        # and a single-element pair without a comma stays literal, so a
        # literal brace filename still answers.
        result = self.run_search(["find", "*.{c,h}", "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "a.c\nsub/ok.c\n")
        result = self.run_search(["grep", "-g", "*.{c,h}", "needle", "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "a.c:1:needle\nsub/ok.c:1:needle\n")
        # b.txt exists for the literal pair to miss on purpose.
        result = self.run_search(["find", "*.{c}", "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")

    def test_multicall_names_and_external_engine(self):
        for name, arguments, expected in (
            ("ai-grep", ["needle", "."], "a.c:1:needle\nsub/ok.c:1:needle\n"),
            ("ai-find", ["*.c", "."], "a.c\nsub/ok.c\n"),
        ):
            result = self.run_search(arguments, name=name)
            self.assertEqual(result.returncode, 0)
            self.assertEqual(result.stdout, expected)
        # The AI_SEARCH_ENGINE switch answers the subcommands too, and a
        # PATH without the engines falls back to the same rows. The
        # engines traverse in readdir order, so the comparison sorts.
        for env in ({"AI_SEARCH_ENGINE": "external"}, {"AI_SEARCH_ENGINE": "external", "PATH": ""}):
            result = self.run_search(["grep", "needle", "."], env=env)
            self.assertEqual(result.returncode, 0)
            self.assertEqual(sorted(result.stdout.splitlines()), ["a.c:1:needle", "sub/ok.c:1:needle"])
            result = self.run_search(["find", "*.c", "."], env=env)
            self.assertEqual(sorted(result.stdout.splitlines()), ["a.c", "sub/ok.c"])
            # The brace glob survives the engine switch: the external
            # row filters expand it, and the fallback walk does too.
            result = self.run_search(["grep", "-g", "*.{c,h}", "needle", "."], env=env)
            self.assertEqual(
                sorted(result.stdout.splitlines()), ["a.c:1:needle", "sub/ok.c:1:needle"]
            )
            result = self.run_search(["find", "*.{c,h}", "."], env=env)
            self.assertEqual(sorted(result.stdout.splitlines()), ["a.c", "sub/ok.c"])

    def test_settings_file_supplies_search_engine(self):
        # A fake rg and fd on PATH prove which engine answered: the
        # settings file turns them on, an exported variable - even an
        # empty one - outranks the file, and a malformed file is a
        # hard error on both commands, not a silent built-in run.
        bin_dir = os.path.join(self.scratch_home(), "bin")
        os.makedirs(bin_dir)
        fake_rg = os.path.join(bin_dir, "rg")
        with open(fake_rg, "w", encoding="utf-8") as handle:
            handle.write("#!/bin/sh\necho 'fake-rg:1:engine-row'\n")
        os.chmod(fake_rg, 0o755)
        fake_fd = os.path.join(bin_dir, "fd")
        with open(fake_fd, "w", encoding="utf-8") as handle:
            handle.write("#!/bin/sh\necho './a.c'\n")
        os.chmod(fake_fd, 0o755)
        home = self.make_settings_home('{\n  "env": {\n    "AI_SEARCH_ENGINE": "external"\n  }\n}\n')
        env = {"HOME": home, "PATH": bin_dir}
        result = self.run_search(["grep", "needle", "."], env=env)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "fake-rg:1:engine-row\n")
        result = self.run_search(["find", "*.c", "."], env=env)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "a.c\n")
        # An empty exported variable still shadows the file's value.
        env = {"HOME": home, "PATH": bin_dir, "AI_SEARCH_ENGINE": ""}
        result = self.run_search(["grep", "needle", "."], env=env)
        self.assertEqual(result.stdout, "a.c:1:needle\nsub/ok.c:1:needle\n")
        result = self.run_search(["find", "*.c", "."], env=env)
        self.assertEqual(result.stdout, "a.c\nsub/ok.c\n")

    def test_search_cli_rejects_malformed_settings_file(self):
        home = self.make_settings_home("{ not json\n")
        env = {"HOME": home}
        result = self.run_search(["grep", "needle", "."], env=env)
        self.assertEqual(result.returncode, 2)
        self.assertIn("malformed JSON", result.stderr)
        result = self.run_search(["find", "*.c", "."], env=env)
        self.assertEqual(result.returncode, 1)
        self.assertIn("malformed JSON", result.stderr)

    def test_search_engine_listed_in_help(self):
        result = self.run_search(["--help"])
        self.assertEqual(result.returncode, 0)
        self.assertIn("AI_SEARCH_ENGINE=external", result.stdout)
        self.assertIn("~/.ai/settings.json", result.stdout)


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
