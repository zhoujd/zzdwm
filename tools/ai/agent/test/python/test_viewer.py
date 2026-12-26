# SPDX-License-Identifier: GPL-3.0-or-later
import fcntl
import os
import pty
import select
import shutil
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
    """StrictTerminal plus K (erase from the cursor to end of line) and
    H (cursor home), which the viewer repaint uses; without honoring K
    a broken repaint that erases its own text looks like content, and
    without H a repaint that forgets to home drifts below the screen."""

    def _csi(self, parameter, final):
        if final == "K":
            if self.row < len(self.grid):
                del self.grid[self.row][self.column:]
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

    def spawn_viewer(self, path, columns=80, rows=24):
        master, slave = pty.openpty()
        fcntl.ioctl(master, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, columns, 0, 0))
        process = subprocess.Popen(
            [EXECUTABLE, "viewer", path],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={"PATH": os.environ["PATH"]},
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
        rows = self.screen(terminal)
        for text in rows:
            if "/ " in text and "lines" in text:
                return text
        return ""

    def test_viewer_renders_file_content(self):
        # The regression: the repaint once emitted CR before the erase,
        # so every rendered row wiped itself and only the status line
        # survived; the strict model catches that because it honors K.
        path, lines = self.sample_file()
        master, process = self.spawn_viewer(path)
        terminal = ViewerTerminal(80, 24)
        terminal.feed(self.drain(master))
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
        self.assertEqual(process.wait(timeout=5), 0)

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
