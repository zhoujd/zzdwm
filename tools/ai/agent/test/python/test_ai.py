# SPDX-License-Identifier: GPL-3.0-or-later
import json
import os
import shutil
import subprocess
import threading
import unittest
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import harness
from harness import (
    ProgressTestRunner,
    named_tool_response,
    text_response,
    tool_response,
)


class SearchEngine:
    """The engine half of examples/searchmock.py: serves the Brave reply
    shape for any GET, echoing the query into each title, so a passing run
    proves the query reached the server URL-encoded. The model half is
    unnecessary here - run_agent's Endpoint already scripts the model."""

    def __init__(self):
        self.queries = []
        outer = self

        class Handler(BaseHTTPRequestHandler):
            def do_GET(self):
                query = urllib.parse.parse_qs(
                    urllib.parse.urlparse(self.path).query).get("q", [""])[0]
                outer.queries.append(query)
                body = json.dumps({"web": {"results": [
                    {"title": "Result one for " + query,
                     "url": "https://example.com/one"},
                    {"title": "Result two for " + query,
                     "url": "https://example.com/two"},
                ]}}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *args):
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()


class AITests(unittest.TestCase):
    # Borrow the AgentHarness harness as plain functions, and keep the class
    # itself out of this module's namespace: unittest.main() runs every
    # TestCase subclass it finds here, imported or not, and subclassing
    # AgentHarness would re-run all of its test methods a second time too.
    run_agent = harness.AgentHarness.run_agent
    scratch_home = harness.AgentHarness.scratch_home
    make_workspace = harness.AgentHarness.make_workspace
    tool_replies = harness.AgentHarness.tool_replies
    pinned_ledger = harness.AgentHarness.pinned_ledger
    pinned_summary = harness.AgentHarness.pinned_summary

    def test_apply_patch_fixes_broken_c_program(self):
        # Replays a real GLM session end to end: a tab-indented C file with
        # seven compile errors, one git-style diff attempt the applier
        # rejects for having no SEARCH/REPLACE hunks, then the five-hunk
        # SEARCH/REPLACE patch (two hunks span multiple lines) that fixed
        # the file in a single call. The patched file must keep its tabs,
        # compile, and run.
        workspace = self.make_workspace(
            {
                "test.c": (
                    "/* test.c: a small running-total program, deliberately broken with\n"
                    "   several compile errors. Fix them all so `cc -o test test.c`\n"
                    "   succeeds and ./test prints the total. */\n"
                    "\n"
                    "#include <stdio.h>\n"
                    "\n"
                    "#define STEPS 5\n"
                    "\n"
                    "static int\n"
                    "step(int value, int by)\n"
                    "{\n"
                    "\treturn value + by;\n"
                    "}\n"
                    "\n"
                    "int\n"
                    "main(void)\n"
                    "{\n"
                    "\tint total\n"
                    "\tint i;\n"
                    "\n"
                    "\ttotal = 0;\n"
                    "\tfor (i = 0; i < STEPS; i++) {\n"
                    "\t\ttotal = step(total i + 1);\n"
                    "\t\tcount++;\n"
                    "\t}\n"
                    '\tprintf("total: %d\\n" total);\n'
                    "\tif (total > LIMIT\n"
                    '\t\tprintf("over the limit\\n");\n'
                    "\treturn 0\n"
                    "}\n"
                )
            }
        )
        git_style = (
            "--- a/test.c\n"
            "+++ b/test.c\n"
            "@@ -18,7 +18,8 @@ main(void)\n"
            " \tint total\n"
            " \tint i;\n"
            " \n"
            " \ttotal = 0;\n"
            " \tfor (i = 0; i < STEPS; i++) {\n"
            " \t\ttotal = step(total i + 1);\n"
            "-\t\tcount++;\n"
            "+\t\ti = i;\n"
            " \t}\n"
            ' \tprintf("total: %d\\n" total);\n'
            " \tif (total > LIMIT\n"
            ' \t\tprintf("over the limit\\n");\n'
            " \treturn 0\n"
            " }\n"
        )
        search_replace = (
            "test.c\n"
            "<<<<<<< SEARCH\n"
            "#define STEPS 5\n"
            "=======\n"
            "#define STEPS 5\n"
            "#define LIMIT 10\n"
            ">>>>>>> REPLACE\n"
            "<<<<<<< SEARCH\n"
            "\tint total\n"
            "=======\n"
            "\tint total;\n"
            ">>>>>>> REPLACE\n"
            "<<<<<<< SEARCH\n"
            "\t\ttotal = step(total i + 1);\n"
            "\t\tcount++;\n"
            "=======\n"
            "\t\ttotal = step(total, i + 1);\n"
            ">>>>>>> REPLACE\n"
            "<<<<<<< SEARCH\n"
            '\tprintf("total: %d\\n" total);\n'
            "\tif (total > LIMIT\n"
            "=======\n"
            '\tprintf("total: %d\\n", total);\n'
            "\tif (total > LIMIT)\n"
            ">>>>>>> REPLACE\n"
            "<<<<<<< SEARCH\n"
            "\treturn 0\n"
            "=======\n"
            "\treturn 0;\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("search_replace", {"patch": git_style}),
                named_tool_response("search_replace", {"patch": search_replace}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
        )
        # The git-style attempt passes the scope preflight (its --- a/test.c
        # path resolves inside the workspace once missing components are
        # rejoined) and the applier rejects the format instead: the model
        # sees the SEARCH/REPLACE expectation and resends correctly.
        self.assertIn(
            "Error: the patch contains no SEARCH/REPLACE hunks.", result.stdout
        )
        replies = self.tool_replies(endpoint, 2)
        self.assertIn(
            "Error: the patch contains no SEARCH/REPLACE hunks.",
            replies[0]["content"],
        )
        self.assertIn(
            "[patch applied: 5 hunks, +7 -7 lines] to test.c", replies[1]["content"]
        )
        with open(os.path.join(workspace, "test.c")) as handle:
            self.assertEqual(
                handle.read(),
                (
                    "/* test.c: a small running-total program, deliberately broken with\n"
                    "   several compile errors. Fix them all so `cc -o test test.c`\n"
                    "   succeeds and ./test prints the total. */\n"
                    "\n"
                    "#include <stdio.h>\n"
                    "\n"
                    "#define STEPS 5\n"
                    "#define LIMIT 10\n"
                    "\n"
                    "static int\n"
                    "step(int value, int by)\n"
                    "{\n"
                    "\treturn value + by;\n"
                    "}\n"
                    "\n"
                    "int\n"
                    "main(void)\n"
                    "{\n"
                    "\tint total;\n"
                    "\tint i;\n"
                    "\n"
                    "\ttotal = 0;\n"
                    "\tfor (i = 0; i < STEPS; i++) {\n"
                    "\t\ttotal = step(total, i + 1);\n"
                    "\t}\n"
                    '\tprintf("total: %d\\n", total);\n'
                    "\tif (total > LIMIT)\n"
                    '\t\tprintf("over the limit\\n");\n'
                    "\treturn 0;\n"
                    "}\n"
                ),
            )
        build = subprocess.run(
            ["cc", "-o", "test", "test.c"], cwd=workspace, capture_output=True, text=True
        )
        self.assertEqual(build.returncode, 0, build.stderr)
        run = subprocess.run(
            [os.path.join(workspace, "test")], capture_output=True, text=True
        )
        self.assertEqual(run.stdout, "total: 15\nover the limit\n")

    def test_apply_patch_recovers_from_codex_envelope(self):
        # Replays the trusted-commands run: the model sends the Codex
        # envelope, gets the rejection naming the envelope and the
        # accepted form, resends it identically anyway, is rejected
        # again with the same localized error, and then converts the
        # change to SEARCH/REPLACE blocks, which apply.
        workspace = self.make_workspace({"notes.md": "intro line\noutro line\n"})
        codex_patch = (
            "*** Begin Patch\n"
            "*** Update File: notes.md\n"
            "@@\n"
            "-intro line\n"
            "+introduction line\n"
            "*** End Patch\n"
        )
        search_replace = (
            "notes.md\n"
            "<<<<<<< SEARCH\n"
            "intro line\n"
            "=======\n"
            "introduction line\n"
            ">>>>>>> REPLACE\n"
        )
        result, endpoint = self.run_agent(
            [
                named_tool_response("search_replace", {"patch": codex_patch}),
                named_tool_response("search_replace", {"patch": codex_patch}),
                named_tool_response("search_replace", {"patch": search_replace}),
                text_response("done"),
            ],
            "diagnose\n\n/exit\n\n",
            full_access=True,
            workspace=workspace,
        )
        self.assertIn("Patch rejected: the Codex envelope", result.stdout)
        replies = self.tool_replies(endpoint, 3)
        for reply in replies[:2]:
            self.assertIn("Codex patch format", reply["content"])
            self.assertIn('"*** Begin Patch"', reply["content"])
            self.assertIn("SEARCH/REPLACE", reply["content"])
        self.assertIn(
            "[patch applied: 1 hunk, +1 -1 lines] to notes.md", replies[2]["content"]
        )
        with open(os.path.join(workspace, "notes.md")) as handle:
            self.assertEqual(handle.read(), "introduction line\noutro line\n")

    def test_read_ledger_carries_multi_file_reads_through_compaction(self):
        # Replays the supervised-run failure shape as one complex task: a
        # multi-file build fix whose window fills mid-task, firing the
        # automatic compaction and then pruning the oldest read turns -
        # the exact moment the real session restarted its exploration.
        # The ledger keeps every served read pinned into the later
        # requests, the fold directive points the model back at it, and
        # the session continues from what it already read to a working
        # binary. The internal summarize request is served from a canned
        # reply so the scripted responses stay aligned across the fold.
        workspace = self.make_workspace(
            {
                "Makefile": "app: main.c calc.c util.c\n\tcc -o app main.c calc.c util.c\n",
                "calc.h": "/* calc.h: integer addition. */\nint add(int a, int b);\n",
                "calc.c": (
                    "/* calc.c: integer addition, deliberately broken. */\n"
                    "#include \"calc.h\"\n"
                    "\n"
                    "int\n"
                    "add(int a, int b)\n"
                    "{\n"
                    "\tretrun a + b;\n"
                    "}\n"
                ),
                "util.h": "/* util.h: integer squaring. */\nint square(int value);\n",
                "util.c": (
                    "/* util.c: integer squaring. */\n"
                    "#include \"util.h\"\n"
                    "\n"
                    "int\n"
                    "square(int value)\n"
                    "{\n"
                    "\treturn value * value;\n"
                    "}\n"
                ),
                "main.c": (
                    "/* main.c: demonstrate the math helpers, deliberately\n"
                    "   missing the util.h include. */\n"
                    "#include <stdio.h>\n"
                    "#include \"calc.h\"\n"
                    "\n"
                    "int\n"
                    "main(void)\n"
                    "{\n"
                    "\tprintf(\"total: %d\\n\", add(2, 3));\n"
                    "\tprintf(\"square: %d\\n\", square(3));\n"
                    "\treturn 0;\n"
                    "}\n"
                ),
            }
        )
        fix_calc = (
            "calc.c\n"
            "<<<<<<< SEARCH\n"
            "\tretrun a + b;\n"
            "=======\n"
            "\treturn a + b;\n"
            ">>>>>>> REPLACE\n"
        )
        fix_main = (
            "main.c\n"
            "<<<<<<< SEARCH\n"
            "#include \"calc.h\"\n"
            "=======\n"
            "#include \"calc.h\"\n"
            "#include \"util.h\"\n"
            ">>>>>>> REPLACE\n"
        )
        responses = [
            tool_response("make"),  # both compile errors at once
            named_tool_response("read_file", {"path": "calc.c"}),
            named_tool_response("read_file", {"path": "calc.h"}),
            named_tool_response("read_file", {"path": "main.c"}),
            named_tool_response("read_file", {"path": "util.c"}),
            named_tool_response("read_file", {"path": "util.h"}),
            named_tool_response("read_file", {"path": "Makefile"}),
            named_tool_response("list_dir", {"path": "."}),
            named_tool_response("search_replace", {"patch": fix_calc}),
            tool_response("make"),  # calc.c fixed; the main.c error remains
            named_tool_response("search_replace", {"patch": fix_main}),
            tool_response("make && ./app"),  # builds and runs, after the fold
            text_response("done"),
        ]
        result, endpoint = self.run_agent(
            responses,
            exec_prompt="fix the program so make succeeds and ./app prints the results",
            full_access=True,
            workspace=workspace,
            summarize_response=text_response(
                "folded: the first build failed with two compile errors; the"
                " sources have been read and the first fix is applied"
            ),
            timeout=60,
        )
        # The task landed: the model saw the error, both fixes, and the run.
        self.assertIn("cc -o app main.c calc.c util.c", result.stdout)
        self.assertIn("total: 5", result.stdout)
        self.assertIn("square: 9", result.stdout)
        run = subprocess.run(
            [os.path.join(workspace, "app")], capture_output=True, text=True
        )
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual(run.stdout, "total: 5\nsquare: 9\n")
        # The window filled mid-task: the automatic pass folded the first
        # turn at the second patch and the plain drops started eating the
        # read turns after it - calc.c's is already gone from the final
        # request while main.c's still rides the window. The ask_user
        # addenda add two boot messages, so the window fills one round
        # sooner and two folds fit before the session ends; the ledger
        # carries through both, the second summarize is the session's
        # last request, and the final chat request is the last entry
        # that is not a summarize shape.
        self.assertEqual(result.stdout.count("[context] Compacted"), 2)
        self.assertIn(
            "[context] Compacted 2 message(s) into the running summary.", result.stdout
        )
        self.assertIn(
            "[context] The read ledger (7 entries) stays pinned across the fold.",
            result.stdout,
        )
        followup = next(
            request
            for request in reversed(endpoint.requests)
            if "running summary" not in (request["messages"][0].get("content") or "")
        )
        summary = self.pinned_summary(followup)
        self.assertIsNotNone(summary)
        self.assertIn("folded: the first build failed", summary["content"])
        ledger = self.pinned_ledger(followup)
        self.assertIsNotNone(ledger)
        self.assertEqual(
            ledger["content"],
            "[read this session] calc.c (full), calc.h (full), main.c (full), "
            "util.c (full), util.h (full), Makefile (full), . (dir). "
            "Do not read these again; earlier reads are folded into the summary.",
        )
        contents = [message.get("content") or "" for message in followup["messages"]]
        self.assertFalse(any("[file read: calc.c" in content for content in contents))
        self.assertTrue(any("[file read: main.c" in content for content in contents))
        # The fold directive rode the window pointing at the ledger.
        self.assertTrue(
            any(
                message.get("role") == "user"
                and (message.get("content") or "").startswith("SYSTEM NOTICE")
                for message in followup["messages"]
            )
        )

    @unittest.skipUnless(
        shutil.which("curl"),
        "the search example shells out to curl")
    def test_example_search_plugin_composes_offline(self):
        # examples/search.l installed from the repo, a mock engine where
        # Brave would be (AI_SEARCH_URL), and the model's web_search call:
        # the schema carries the plugin tool after the built-ins, the
        # handler's curl command runs under full access, and the
        # title/URL lines the Lisp JSON bridge extracted ride back as
        # the tool result - the add-lisp-json-bridge.md composition
        # pinned against the shipped example file.
        with open(os.path.join(os.path.dirname(__file__), "../..",
                               "examples", "search.l")) as handle:
            plugin = handle.read()
        workspace = self.make_workspace({".agents/lisp/search.l": plugin})
        engine = SearchEngine()
        self.addCleanup(engine.close)
        result, endpoint = self.run_agent(
            [
                named_tool_response("web_search", {"query": "rust async"}),
                text_response("done"),
            ],
            exec_prompt="search the web for rust async",
            full_access=True,
            cwd=workspace,
            extra_env={"AI_SEARCH_URL": "http://127.0.0.1:%d/search" % engine.port},
        )
        names = [tool["function"]["name"] for tool in endpoint.requests[0]["tools"]]
        self.assertIn("web_search", names)
        self.assertIn("[AI runs lisp tool]: web_search", result.stdout)
        self.assertIn("[plugin requests command]: curl", result.stdout)
        # The engine saw the query URL-encoded, and the tool result rode
        # back as title/URL lines extracted in Lisp, jq gone.
        self.assertEqual(engine.queries, ["rust async"])
        replies = self.tool_replies(endpoint)
        self.assertIn("Result one for rust async\thttps://example.com/one",
                      replies[0]["content"])
        self.assertIn("done", result.stdout)


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
