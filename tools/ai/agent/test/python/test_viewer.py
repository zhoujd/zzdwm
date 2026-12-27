# SPDX-License-Identifier: GPL-3.0-or-later
import fcntl
import os
import pty
import select
import shutil
import signal
import struct
import subprocess
import tempfile
import termios
import time
import unittest

from harness import (
    AgentHarness, EXECUTABLE, ProgressTestRunner, register_pty_cleanup,
)
from test_editor import StrictTerminal


class ViewerTerminal(StrictTerminal):
    """StrictTerminal plus K (erase from the cursor to end of line), H
    (cursor home), and the ?1049 private-mode enter/leave of the
    alternate screen; without honoring K a broken repaint that erases
    its own text looks like content, and without H a repaint that
    forgets to home drifts below the screen."""

    def __init__(self, columns, rows):
        super().__init__(columns, rows)
        self.altscreen = False

    def _csi(self, parameter, final):
        if final == "J" and parameter == "2":
            # ED2 clears the whole display, not from the cursor; the
            # redraw key sends it before repainting.
            self.grid = []
            self.pending = False
            return
        if final == "K":
            if self.row < len(self.grid):
                del self.grid[self.row][self.column:]
            return
        if final in ("h", "l") and parameter.lstrip("?") == "1049":
            self.altscreen = final == "h"
            if not self.altscreen:
                # Leaving the alternate screen restores the saved
                # primary content, which the model never saw: nothing
                # the view drew may remain.
                self.grid = []
                self.row = 0
                self.column = 0
                self.pending = False
            return
        if final == "H":
            parts = parameter.split(";") if parameter else []
            self.row = int(parts[0]) - 1 if parts and parts[0].isdigit() else 0
            self.column = (int(parts[1]) - 1
                           if len(parts) > 1 and parts[1].isdigit() else 0)
            if self.row < 0:
                self.row = 0
            if self.column < 0:
                self.column = 0
            self.pending = False
            return
        super()._csi(parameter, final)


class ViewerTests(AgentHarness):

    def sample_file(self, lines=30):
        # More lines than the 24-row pty shows, so the status line and
        # the scroll keys have somewhere to go.
        directory = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, directory, ignore_errors=True)
        path = os.path.join(directory, "sample.txt")
        with open(path, "w") as handle:
            for index in range(lines):
                handle.write(f"line-{index:02d} sample content\n")
        return path, lines

    def spawn_viewer(self, path, columns=80, rows=24, extra_env=None):
        master, slave = pty.openpty()
        fcntl.ioctl(master, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, columns, 0, 0))
        environment = {"PATH": os.environ["PATH"]}
        if extra_env:
            environment.update(extra_env)
        process = subprocess.Popen(
            [EXECUTABLE, "viewer", path],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env=environment,
        )
        os.close(slave)
        register_pty_cleanup(self, process, master)
        return master, process

    def drain(self, master, quiet_rounds=3):
        # Collect output until the pty falls quiet for a few poll rounds:
        # one render is a burst of writes, and a key's repaint follows it.
        data = b""
        quiet = 0
        while quiet < quiet_rounds:
            ready, _, _ = select.select([master], [], [], 0.05)
            if not ready:
                quiet += 1
                continue
            quiet = 0
            try:
                chunk = os.read(master, 4096)
            except OSError:
                break
            if not chunk:
                break
            data += chunk
        return data

    def screen(self, terminal):
        return [terminal.line_text(row) for row in range(terminal.rows)]

    def status_line(self, terminal):
        # The status or prompt line is always the last terminal row.
        return self.screen(terminal)[-1]

    def test_viewer_renders_file_content(self):
        # The regression: the repaint once emitted CR before the erase,
        # so every rendered row wiped itself and only the status line
        # survived; the strict model catches that because it honors K.
        path, lines = self.sample_file()
        master, process = self.spawn_viewer(path)
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        self.assertTrue(terminal.altscreen, "view did not enter the alternate screen")
        rendered = self.screen(terminal)
        self.assertTrue(
            rendered[0].startswith("line-00 sample content"),
            f"first row did not render the file:\n{rendered}",
        )
        self.assertIn("line-22 sample content", rendered)
        self.assertTrue(
            all("line-" in text for text in rendered[:23]),
            f"a rendered row wiped itself:\n{rendered}",
        )
        self.assertIn("1 / 30 lines", self.status_line(terminal))
        os.write(master, b"q")
        terminal.feed(self.drain(master))
        self.assertEqual(process.wait(timeout=5), 0)
        self.assertFalse(terminal.altscreen, "quit left the alternate screen")
        self.assertEqual(self.screen(terminal), [""] * 24)

    def test_viewer_signal_leaves_the_alternate_screen(self):
        # A signal — SIGINT, the C-C of a real terminal, or SIGTERM —
        # must not strand the terminal on the alternate screen: the
        # loop unwinds through the same restore as a clean quit.
        for signal_number in (signal.SIGINT, signal.SIGTERM):
            path, lines = self.sample_file()
            master, process = self.spawn_viewer(path)
            terminal = ViewerTerminal(80, 24)
            terminal.feed(self.drain(master))
            self.assertTrue(terminal.altscreen,
                            "view did not enter the alternate screen")
            process.send_signal(signal_number)
            terminal.feed(self.drain(master, quiet_rounds=5))
            self.assertEqual(process.wait(timeout=5), 130)
            self.assertFalse(terminal.altscreen,
                             "signal left the alternate screen")

    def test_viewer_scrolls_lines_and_pages(self):
        # 60 lines keeps the scroll target away from the final-page
        # clamp, so each key lands on its expected row.
        path, lines = self.sample_file(lines=60)
        master, process = self.spawn_viewer(path)
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        os.write(master, b"j")
        terminal.feed(self.drain(master))
        self.assertIn("2 / 60 lines", self.status_line(terminal))
        self.assertIn("line-01 sample content", self.screen(terminal))
        # One page down from row 1 is 23 rows: line-24 lands on top.
        os.write(master, b" ")
        terminal.feed(self.drain(master))
        self.assertIn("25 / 60 lines", self.status_line(terminal))
        self.assertIn("line-24 sample content", self.screen(terminal))
        os.write(master, b"k")
        terminal.feed(self.drain(master))
        self.assertIn("24 / 60 lines", self.status_line(terminal))
        os.write(master, b"g")
        terminal.feed(self.drain(master))
        self.assertIn("1 / 60 lines", self.status_line(terminal))
        os.write(master, b"q")
        self.assertEqual(process.wait(timeout=5), 0)

    def test_viewer_page_clamps_to_the_final_page(self):
        # 30 lines with 23 visible: jumping past the end must stop at
        # the full final page, top row 7, not scroll the view empty.
        path, lines = self.sample_file()
        master, process = self.spawn_viewer(path)
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        os.write(master, b"G")
        terminal.feed(self.drain(master))
        self.assertIn("8 / 30 lines", self.status_line(terminal))
        self.assertTrue(
            self.screen(terminal)[0].startswith("line-07"),
            f"final page did not clamp to a full screen:\n{self.screen(terminal)}",
        )
        os.write(master, b"q")
        self.assertEqual(process.wait(timeout=5), 0)

    def test_viewer_less_keys_scroll_and_quit(self):
        # The key set mirrors less: y/Enter/f/d/u/< >/ plus the arrows,
        # and C-C quits with the interrupted status instead of 0.
        path, lines = self.sample_file(lines=60)
        master, process = self.spawn_viewer(path)
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        for key, expected, top in [
            (b"\r", "2 / 60 lines", "line-01"),   # Enter: one line down
            (b"\x1b[A", "1 / 60 lines", "line-00"),  # Up arrow
            (b"y", "1 / 60 lines", "line-00"),    # y: up clamps at the top
            (b"f", "24 / 60 lines", "line-23"),   # f: one page down
            (b"b", "1 / 60 lines", "line-00"),    # b: one page up
            (b"d", "12 / 60 lines", "line-11"),   # d: half a page (11 rows)
            (b"u", "1 / 60 lines", "line-00"),    # u: half a page back
            (b"\x1b[B", "2 / 60 lines", "line-01"),  # Down arrow
            (b">", "38 / 60 lines", "line-37"),   # >: jump to the last line
            (b"<", "1 / 60 lines", "line-00"),    # <: jump to the first
        ]:
            os.write(master, key)
            terminal.feed(self.drain(master))
            self.assertIn(expected, self.status_line(terminal),
                          f"key {key!r} did not report {expected}:\n"
                          f"{self.status_line(terminal)}")
            self.assertTrue(
                self.screen(terminal)[0].startswith(top),
                f"key {key!r} did not put {top} on top:\n{self.screen(terminal)[:3]}",
            )
        # The pty has ISIG on, so a raw C-C byte becomes SIGINT before
        # it reaches the viewer; turn it off to exercise the in-band
        # fallback the viewer keeps for terminals without ISIG.
        attrs = termios.tcgetattr(master)
        attrs[3] &= ~termios.ISIG
        termios.tcsetattr(master, termios.TCSANOW, attrs)
        os.write(master, b"\x03")
        self.assertEqual(process.wait(timeout=5), 130)

    def test_viewer_saves_buffer_to_a_log_file(self):
        # s prompts on the status line; the typed path receives the
        # exact bytes of the buffer, and cancel saves nothing.
        path, lines = self.sample_file(lines=60)
        directory = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, directory, ignore_errors=True)
        log_path = os.path.join(directory, "copy.log")
        master, process = self.spawn_viewer(path)
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        os.write(master, b"s")
        terminal.feed(self.drain(master))
        self.assertIn("save to:", self.status_line(terminal))
        os.write(master, log_path.encode() + b"\r")
        terminal.feed(self.drain(master))
        self.assertIn(f"saved to {log_path}", self.status_line(terminal))
        with open(log_path, "rb") as handle:
            saved = handle.read()
        with open(path, "rb") as handle:
            self.assertEqual(saved, handle.read())
        os.write(master, b"q")
        self.assertEqual(process.wait(timeout=5), 0)

    def test_viewer_command_prompt_jumps_and_quits(self):
        # : takes only q, g, G, and a line number; anything else is an
        # unknown command, named on the status line.
        path, lines = self.sample_file(lines=60)
        master, process = self.spawn_viewer(path)
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        os.write(master, b":")
        terminal.feed(self.drain(master))
        self.assertEqual(self.status_line(terminal), ":")
        os.write(master, b"25\r")
        terminal.feed(self.drain(master))
        self.assertIn("25 / 60 lines", self.status_line(terminal))
        self.assertTrue(self.screen(terminal)[0].startswith("line-24"))
        os.write(master, b":G\r")
        terminal.feed(self.drain(master))
        self.assertIn("38 / 60 lines", self.status_line(terminal))
        os.write(master, b":g\r")
        terminal.feed(self.drain(master))
        self.assertIn("1 / 60 lines", self.status_line(terminal))
        os.write(master, b":x\r")
        terminal.feed(self.drain(master))
        self.assertIn("unknown command: x", self.status_line(terminal))
        # A past-the-end number clamps to the last line.
        os.write(master, b":999\r")
        terminal.feed(self.drain(master))
        self.assertIn("60 / 60 lines", self.status_line(terminal))
        self.assertTrue(self.screen(terminal)[0].startswith("line-59"))
        os.write(master, b":q\r")
        self.assertEqual(process.wait(timeout=5), 0)

    def test_viewer_searches_forward_and_back(self):
        # / types its pattern on the status line and jumps forward past
        # the screen top; n and N repeat it; the comparison folds case
        # unless the pattern holds an uppercase letter, like less.
        path, lines = self.sample_file(lines=60)
        master, process = self.spawn_viewer(path)
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        os.write(master, b"/")
        terminal.feed(self.drain(master))
        self.assertEqual(self.status_line(terminal), "/")
        os.write(master, b"line-4\r")
        terminal.feed(self.drain(master))
        self.assertIn("41 / 60 lines", self.status_line(terminal))
        self.assertTrue(
            self.screen(terminal)[0].startswith("line-40"),
            f"search did not land on the match:\n{self.screen(terminal)[:3]}",
        )
        os.write(master, b"n")
        terminal.feed(self.drain(master))
        self.assertIn("42 / 60 lines", self.status_line(terminal))
        os.write(master, b"N")
        terminal.feed(self.drain(master))
        self.assertIn("41 / 60 lines", self.status_line(terminal))
        os.write(master, b"/LINE-40\r")
        terminal.feed(self.drain(master))
        self.assertIn("pattern not found", self.status_line(terminal))
        os.write(master, b"/zebra\r")
        terminal.feed(self.drain(master))
        self.assertIn("pattern not found: zebra", self.status_line(terminal))
        os.write(master, b"q")
        self.assertEqual(process.wait(timeout=5), 0)

    def test_viewer_follows_a_growing_file(self):
        # F parks on the last line and repaints as the file grows; C-C
        # (SIGINT) stops the follow without leaving the view, so q
        # still quits with status 0 afterwards.
        path, lines = self.sample_file(lines=60)
        master, process = self.spawn_viewer(path)
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        os.write(master, b"F")
        terminal.feed(self.drain(master))
        self.assertIn("38 / 60 lines", self.status_line(terminal))
        with open(path, "a") as handle:
            handle.write("followed line one\nfollowed line two\n")
        # The follow loop polls for growth on a half-second timeout, so
        # give it one cycle before reading the repaint.
        time.sleep(1.0)
        terminal.feed(self.drain(master))
        self.assertIn("40 / 62 lines", self.status_line(terminal))
        rendered = self.screen(terminal)
        self.assertTrue(
            rendered[0].startswith("line-39"),
            f"follow did not park on the final page:\n{rendered[:3]}",
        )
        self.assertIn("followed line two", rendered)
        process.send_signal(signal.SIGINT)
        time.sleep(0.2)
        self.assertIsNone(process.poll(),
                          "SIGINT during follow quit the view")
        os.write(master, b"q")
        self.assertEqual(process.wait(timeout=5), 0)

    def test_viewer_redraws_the_screen(self):
        # C-L clears the display and repaints; r is the same redraw.
        path, lines = self.sample_file(lines=60)
        master, process = self.spawn_viewer(path)
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        os.write(master, b"jjj")
        terminal.feed(self.drain(master))
        os.write(master, b"\x0c")
        terminal.feed(self.drain(master))
        self.assertIn("4 / 60 lines", self.status_line(terminal))
        self.assertTrue(
            self.screen(terminal)[0].startswith("line-03"),
            f"redraw lost the view:\n{self.screen(terminal)[:3]}",
        )
        os.write(master, b"r")
        terminal.feed(self.drain(master))
        self.assertTrue(
            self.screen(terminal)[0].startswith("line-03"),
            f"r lost the view:\n{self.screen(terminal)[:3]}",
        )
        os.write(master, b"q")
        self.assertEqual(process.wait(timeout=5), 0)

    def test_viewer_prompts_draw_only_the_typed_text(self):
        # The prompt line must be bounded by the typed length, never by
        # a string terminator: the first draw happens before any key has
        # written one, so a strlen-based draw read stale or uninitialized
        # stack bytes into the prompt (the F6 pager showed ":8" and
        # garbage after a clean ":" was typed).
        path, lines = self.sample_file(lines=60)
        master, process = self.spawn_viewer(path)
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        os.write(master, b":")
        terminal.feed(self.drain(master))
        self.assertEqual(
            self.status_line(terminal),
            ":",
            f"command prompt drew more than its label:\n{self.status_line(terminal)!r}",
        )
        # Cancelled text must not reappear when the prompt reopens.
        os.write(master, b"\x1b")
        terminal.feed(self.drain(master))
        self.assertIn("1 / 60 lines", self.status_line(terminal))
        os.write(master, b"s")
        terminal.feed(self.drain(master))
        os.write(master, b"abc")
        terminal.feed(self.drain(master))
        os.write(master, b"\x1b")
        terminal.feed(self.drain(master))
        self.assertIn("1 / 60 lines", self.status_line(terminal))
        os.write(master, b":")
        terminal.feed(self.drain(master))
        self.assertEqual(
            self.status_line(terminal),
            ":",
            f"reopened prompt echoed the cancelled text:\n{self.status_line(terminal)!r}",
        )
        os.write(master, b"q\r")
        self.assertEqual(process.wait(timeout=5), 0)

    def test_viewer_pipes_data_with_keys_on_the_tty(self):
        # "-" with a pipe on stdin and a tty on stdout pages
        # interactively like less: the data stream stays on stdin while
        # termios and keys come from the controlling terminal, so the
        # child must own the pty as its ctty for /dev/tty to resolve.
        path, lines = self.sample_file(lines=60)
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ,
                    struct.pack("HHHH", 24, 80, 0, 0))

        def acquire_controlling_terminal():
            os.setsid()
            fcntl.ioctl(slave, termios.TIOCSCTTY, 0)

        process = subprocess.Popen(
            [EXECUTABLE, "viewer", "-"],
            stdin=subprocess.PIPE,
            stdout=slave,
            stderr=slave,
            pass_fds=(slave,),
            preexec_fn=acquire_controlling_terminal,
            env={"PATH": os.environ["PATH"]},
        )
        os.close(slave)
        register_pty_cleanup(self, process, master)
        with open(path, "rb") as handle:
            process.stdin.write(handle.read())
        process.stdin.close()
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        self.assertTrue(terminal.altscreen,
                        "piped view did not enter the alternate screen")
        self.assertIn("1 / 60 lines", self.status_line(terminal))
        os.write(master, b"j")
        terminal.feed(self.drain(master))
        self.assertIn("2 / 60 lines", self.status_line(terminal))
        os.write(master, b"q")
        self.assertEqual(process.wait(timeout=5), 0)

    def test_viewer_shows_help_in_view(self):
        # h and ? draw the key list over the view; one key returns to
        # the paging with the position untouched.
        path, lines = self.sample_file(lines=60)
        master, process = self.spawn_viewer(path)
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        os.write(master, b"h")
        terminal.feed(self.drain(master))
        rendered = self.screen(terminal)
        self.assertTrue(
            any("Keys:" in text for text in rendered),
            f"h did not draw the key list:\n{rendered}",
        )
        self.assertTrue(
            any("scroll one line down" in text for text in rendered),
            f"help lost the key rows:\n{rendered}",
        )
        self.assertTrue(
            any("press any key to return" in text for text in rendered),
            f"help lost the return hint:\n{rendered}",
        )
        os.write(master, b"x")
        terminal.feed(self.drain(master))
        self.assertIn("1 / 60 lines", self.status_line(terminal))
        self.assertTrue(
            self.screen(terminal)[0].startswith("line-00"),
            f"returning from help lost the view:\n{self.screen(terminal)[:3]}",
        )
        os.write(master, b"?")
        terminal.feed(self.drain(master))
        self.assertTrue(
            any("show this help" in text for text in self.screen(terminal)),
            f"? did not draw the key list:\n{self.screen(terminal)}",
        )
        # q quits from the help too, like less.
        os.write(master, b"q")
        self.assertEqual(process.wait(timeout=5), 0)

    def test_viewer_hands_the_file_to_ai_pager(self):
        # A non-empty AI_PAGER bypasses the built-in view entirely: the
        # named command receives the file, and its exit status and
        # output become the viewer's.
        path, lines = self.sample_file()
        with open(path, "rb") as handle:
            content = handle.read()
        process = subprocess.run(
            [EXECUTABLE, "viewer", path],
            capture_output=True,
            env={"PATH": os.environ["PATH"], "AI_PAGER": "cat"},
            timeout=5,
        )
        self.assertEqual(process.returncode, 0)
        self.assertEqual(process.stdout, content)
        process = subprocess.run(
            [EXECUTABLE, "viewer", path],
            capture_output=True,
            env={"PATH": os.environ["PATH"], "AI_PAGER": "false"},
            timeout=5,
        )
        self.assertEqual(process.returncode, 1)

    def test_viewer_reads_ai_pager_from_settings(self):
        # AI_PAGER can live in ~/.ai/settings.json's env object like
        # any other key; the real environment outranks the file; a
        # malformed file is a hard error; an empty file value leaves
        # the built-in pager in place.
        path, lines = self.sample_file()
        with open(path, "rb") as handle:
            content = handle.read()

        def settings_home(payload):
            home = tempfile.mkdtemp()
            self.addCleanup(shutil.rmtree, home, ignore_errors=True)
            os.makedirs(os.path.join(home, ".ai"))
            with open(os.path.join(home, ".ai", "settings.json"), "w") as handle:
                handle.write(payload)
            return home

        home = settings_home('{"env": {"AI_PAGER": "cat"}}\n')
        process = subprocess.run(
            [EXECUTABLE, "viewer", path],
            capture_output=True,
            env={"PATH": os.environ["PATH"], "HOME": home},
            timeout=5,
        )
        self.assertEqual(process.returncode, 0)
        self.assertEqual(process.stdout, content)
        process = subprocess.run(
            [EXECUTABLE, "viewer", path],
            capture_output=True,
            env={"PATH": os.environ["PATH"], "HOME": home,
                 "AI_PAGER": "false"},
            timeout=5,
        )
        self.assertEqual(process.returncode, 1)
        home = settings_home('{"env": {"AI_PAGER": "cat"}}\n{broken')
        process = subprocess.run(
            [EXECUTABLE, "viewer", path],
            capture_output=True,
            env={"PATH": os.environ["PATH"], "HOME": home},
            timeout=5,
        )
        self.assertEqual(process.returncode, 1)
        self.assertIn(b"malformed JSON", process.stderr)
        home = settings_home('{"env": {"AI_PAGER": ""}}\n')
        master, process = self.spawn_viewer(path, extra_env={"HOME": home})
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
        self.assertTrue(terminal.altscreen,
                        "empty AI_PAGER did not page in the view")
        self.assertIn("1 / 30 lines", self.status_line(terminal))
        os.write(master, b"q")
        self.assertEqual(process.wait(timeout=5), 0)

    def test_viewer_dash_pages_standard_input(self):
        # "-" with a pipe has no tty at either end, so the viewer is a
        # plain cat: the content must come through untouched.
        process = subprocess.run(
            [EXECUTABLE, "viewer", "-"],
            input=b"piped content\n",
            capture_output=True,
            env={"PATH": os.environ["PATH"]},
            timeout=5,
        )
        self.assertEqual(process.returncode, 0)
        self.assertIn(b"piped content\n", process.stdout)


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
