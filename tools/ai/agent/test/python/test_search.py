# SPDX-License-Identifier: GPL-3.0-or-later
"""The `ai grep` and `ai find` subcommands as standalone CLIs: rows on
stdout, the host tools' exit contracts, and the engine behaviors the
docs pin that no other layer covers."""

import os
import subprocess
import unittest

from harness import EXECUTABLE, AgentHarness, ProgressTestRunner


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

    def test_walk_depth_budget_truncates(self):
        # The walkers refuse to descend past the depth budget, and the
        # refusal aborts the whole walk: the chain's directories stand up
        # to the budget, the file at the bottom is unreachable, and the
        # siblings sorted after the chain vanish too. Both commands say
        # so on stderr while the rows before the trip still stand and
        # the exit codes stay plain.
        chain = os.path.join(*(f"d{index}" for index in range(50)))
        deep = os.path.join(self.workspace, chain, "deep.c")
        os.makedirs(os.path.dirname(deep))
        with open(deep, "w", encoding="utf-8") as handle:
            handle.write("needle\n")
        result = self.run_search(["find", "*", "."])
        self.assertEqual(result.returncode, 0)
        self.assertIn("d0/", result.stdout)
        self.assertNotIn("deep.c", result.stdout)
        self.assertNotIn("sub/", result.stdout.splitlines())
        self.assertIn("truncated", result.stderr)
        result = self.run_search(["grep", "needle", "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "a.c:1:needle\n")
        self.assertIn("truncated", result.stderr)

    def test_walk_entries_budget_truncates(self):
        # The entries budget stops the walk after twenty thousand entries.
        # A no-match grep over more files than that keeps an empty body -
        # the output cap cannot fire - so the stderr note can only come
        # from the stopped walk, and the exit code is still grep's plain
        # no-match code rather than an error.
        for index in range(20005):
            path = os.path.join(self.workspace, f"f{index:05}.c")
            with open(path, "w", encoding="utf-8") as handle:
                handle.write("plain\n")
        result = self.run_search(["grep", "absent", "."])
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")
        self.assertIn("truncated", result.stderr)

    def test_walk_skips_symlinks(self):
        # The walker lstats every entry, so a link to a file and a link to
        # a directory are both skipped: no row for either link and no
        # descent through the directory link.
        os.symlink("a.c", os.path.join(self.workspace, "link.c"))
        os.symlink("sub", os.path.join(self.workspace, "linkdir"))
        result = self.run_search(["find", "*", "."])
        self.assertEqual(result.returncode, 0)
        rows = result.stdout.splitlines()
        self.assertIn("a.c", rows)
        self.assertIn("sub/", rows)
        self.assertNotIn("link.c", rows)
        self.assertNotIn("linkdir/", rows)
        self.assertNotIn("linkdir/ok.c", rows)

    def test_bracket_class_globs(self):
        # A bracket class narrows the glob one character at a time on both
        # command lines, and a pattern with a slash matches the whole
        # relative path rather than a basename.
        for name in ("n1.c", "n2.c", "n3.c"):
            path = os.path.join(self.workspace, name)
            with open(path, "w", encoding="utf-8") as handle:
                handle.write("needle\n")
        result = self.run_search(["find", "n[12].c", "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "n1.c\nn2.c\n")
        result = self.run_search(["grep", "-g", "n[12].c", "needle", "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "n1.c:1:needle\nn2.c:1:needle\n")
        result = self.run_search(["find", "sub/*.c", "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "sub/ok.c\n")

    def test_brace_expansion_product_and_bound(self):
        # Several brace groups expand into their product, an alternation
        # carries up to 32 alternatives, and an over-bound pattern reads
        # literally: the matcher only widens, it never invents a match.
        for name in ("m1.c", "m2.c", "n1.c", "n2.c", "n3.c"):
            path = os.path.join(self.workspace, name)
            with open(path, "w", encoding="utf-8") as handle:
                handle.write("needle\n")
        result = self.run_search(["find", "{n,m}{1,2}.c", "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "m1.c\nm2.c\nn1.c\nn2.c\n")
        for index in range(1, 34):
            path = os.path.join(self.workspace, f"v{index:02}.c")
            with open(path, "w", encoding="utf-8") as handle:
                handle.write("plain\n")
        within = "v{" + ",".join(f"{index:02}" for index in range(1, 33)) + "}.c"
        result = self.run_search(["find", within, "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "".join(f"v{index:02}.c\n" for index in range(1, 33)))
        beyond = "v{" + ",".join(f"{index:02}" for index in range(1, 34)) + "}.c"
        result = self.run_search(["find", beyond, "."])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")

    def test_context_line_budget_asymmetry(self):
        # The 4 KB line cap binds only the before-context ring: an
        # after-context neighbor rides the match-row path and prints
        # whole, as does a match row of the same length, while a skipped
        # before-neighbor leaves a hole that stands in as the bare --
        # separator. A line past the 64 KB match cap is skipped outright,
        # so it is no match at all.
        with open(os.path.join(self.workspace, "ctx.c"), "w", encoding="utf-8") as handle:
            handle.write("plain\nneedle\n" + "x" * 5000 + "\n")
        result = self.run_search(["grep", "-C", "1", "needle", "ctx.c"])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "ctx.c:1:plain\nctx.c:2:needle\nctx.c:3:" + "x" * 5000 + "\n")
        with open(os.path.join(self.workspace, "pre.c"), "w", encoding="utf-8") as handle:
            handle.write("plain\n" + "y" * 5000 + "\nneedle\nplain\n")
        result = self.run_search(["grep", "-C", "1", "needle", "pre.c"])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "pre.c:1:plain\n--\npre.c:3:needle\npre.c:4:plain\n")
        with open(os.path.join(self.workspace, "big.c"), "w", encoding="utf-8") as handle:
            handle.write("needle" + "y" * 5000 + "\n")
        result = self.run_search(["grep", "needle", "big.c"])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "big.c:1:needle" + "y" * 5000 + "\n")
        with open(os.path.join(self.workspace, "huge.c"), "w", encoding="utf-8") as handle:
            handle.write("needle" + "z" * 70000 + "\n")
        result = self.run_search(["grep", "needle", "huge.c"])
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")

    def test_context_groups_separated_by_double_dash(self):
        # Matches far enough apart print as disjoint groups with a bare --
        # row between them, so the context window never fakes adjacency.
        lines = ["needle", "one"] + ["far"] * 6 + ["near", "needle"]
        with open(os.path.join(self.workspace, "gap.c"), "w", encoding="utf-8") as handle:
            handle.write("\n".join(lines) + "\n")
        result = self.run_search(["grep", "-C", "1", "needle", "gap.c"])
        self.assertEqual(result.returncode, 0)
        self.assertEqual(
            result.stdout, "gap.c:1:needle\ngap.c:2:one\n--\ngap.c:9:near\ngap.c:10:needle\n"
        )

    def test_output_cap_truncates_rows(self):
        # Match rows fill the shared 64 KB output window: the body stops
        # at the cap mid-stream, the truncation note moves to stderr, and
        # the rows already emitted still count as a match success.
        with open(os.path.join(self.workspace, "cap.c"), "w", encoding="utf-8") as handle:
            handle.write(("needle " + "p" * 40 + "\n") * 4000)
        result = self.run_search(["grep", "needle", "cap.c"])
        self.assertEqual(result.returncode, 0)
        self.assertLessEqual(len(result.stdout), 64 * 1024)
        self.assertTrue(result.stdout.startswith("cap.c:1:needle"))
        self.assertIn("truncated", result.stderr)

    def test_external_engine_trouble_falls_back(self):
        # An engine that dies outright is engine trouble, so the built-in
        # walker answers with the real rows. rg's exit 1 is the documented
        # no-matches case: that result stands as an empty engine run
        # instead of triggering the fallback.
        bin_dir = os.path.join(self.scratch_home(), "bin")
        os.makedirs(bin_dir)
        fake_rg = os.path.join(bin_dir, "rg")
        with open(fake_rg, "w", encoding="utf-8") as handle:
            handle.write("#!/bin/sh\nexit 3\n")
        os.chmod(fake_rg, 0o755)
        env = {"PATH": bin_dir, "AI_SEARCH_ENGINE": "external"}
        result = self.run_search(["grep", "needle", "."], env=env)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "a.c:1:needle\nsub/ok.c:1:needle\n")
        with open(fake_rg, "w", encoding="utf-8") as handle:
            handle.write("#!/bin/sh\nexit 1\n")
        result = self.run_search(["grep", "needle", "."], env=env)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")

    def test_external_engine_rows_filtered_by_glob(self):
        # rg never sees the glob on its command line - a whitelisting
        # --glob would un-ignore files - so the captured rows are filtered
        # afterwards: the ignored junk.log row drops out, the .c row
        # stands.
        bin_dir = os.path.join(self.scratch_home(), "bin")
        os.makedirs(bin_dir)
        fake_rg = os.path.join(bin_dir, "rg")
        with open(fake_rg, "w", encoding="utf-8") as handle:
            handle.write("#!/bin/sh\necho 'junk.log:1:needle'\necho 'a.c:1:needle'\n")
        os.chmod(fake_rg, 0o755)
        env = {"PATH": bin_dir, "AI_SEARCH_ENGINE": "external"}
        result = self.run_search(["grep", "-g", "*.c", "needle", "."], env=env)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "a.c:1:needle\n")

    def test_context_stays_builtin_with_external_engine(self):
        # The external dispatch only rides context-free searches of a
        # directory: with -C set the engine sitting on PATH is never
        # consulted, so the built-in walker answers with context rows even
        # though the very same engine answers the context-free call.
        bin_dir = os.path.join(self.scratch_home(), "bin")
        os.makedirs(bin_dir)
        fake_rg = os.path.join(bin_dir, "rg")
        with open(fake_rg, "w", encoding="utf-8") as handle:
            handle.write("#!/bin/sh\necho 'fake-rg:1:engine-row'\n")
        os.chmod(fake_rg, 0o755)
        env = {"PATH": bin_dir, "AI_SEARCH_ENGINE": "external"}
        result = self.run_search(["grep", "needle", "."], env=env)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "fake-rg:1:engine-row\n")
        result = self.run_search(["grep", "-C", "1", "needle", "."], env=env)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "a.c:1:needle\na.c:2:plain\nsub/ok.c:1:needle\n")


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
