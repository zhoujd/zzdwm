# SPDX-License-Identifier: GPL-3.0-or-later
import os
import pty
import select
import signal
import subprocess
import time
import unittest

from harness import (
    AgentHarness, EXECUTABLE, read_until, register_pty_cleanup,
    ProgressTestRunner,
)

class EditorTests(AgentHarness):

    def spawn_editor(self):
        # The standalone editor is the thinnest shell around editor_read:
        # no endpoint, no session, one buffer printed on exit, so every
        # binding maps straight onto the submitted text.
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE, "editor"],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={"PATH": os.environ["PATH"]},
        )
        os.close(slave)
        register_pty_cleanup(self, process, master)
        return master, process, read_until(master, b"[Edit]: ", 10)

    def submit(self, master, process, key=b"\r", timeout=5):
        # Send the submitting key — Enter, or C-D at the input end — and
        # collect everything the pty prints past the echo until the
        # process is gone and quiet.
        os.write(master, key)
        deadline = time.time() + timeout
        output = b""
        while time.time() < deadline:
            chunk = read_until(master, b"\n", 0.2)
            output += chunk
            if process.poll() is not None and not chunk:
                break
        return output

    def final_line(self, output):
        # The submitted buffer is the last thing the editor prints; the
        # pty turns its newlines into CRLF on the way out.
        return output.replace(b"\r\n", b"\n").rstrip(b"\n").splitlines()[-1]

    def drain_available(self, master):
        # One pass over whatever the pty holds right now: the too-long
        # feed below needs the echo drained while it streams, or the
        # child blocks on its own echo and the writes wedge.
        data = b""
        while True:
            ready, _, _ = select.select([master], [], [], 0.05)
            if not ready:
                break
            try:
                chunk = os.read(master, 4096)
            except OSError:
                break
            if not chunk:
                break
            data += chunk
        return data

    def test_editor_command_prints_edited_text(self):
        # UTF-8 survives the round trip and backspace removes a whole
        # rune, not one byte of it.
        master, process, output = self.spawn_editor()
        os.write(master, "你好".encode())
        output += read_until(master, "你好".encode(), 5)
        os.write(master, b"\x7f")
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertEqual(output.count("好".encode()), 1)
        self.assertEqual(self.final_line(output), "你".encode())

    def test_editor_command_arrow_and_home_end_keys_move(self):
        # Arrows and both Home/End spellings move like C-B/C-F/C-A/C-E, so
        # the CSI and tilde forms land the cursor identically.
        master, process, output = self.spawn_editor()
        os.write(master, b"ab")
        output += read_until(master, b"ab", 5)
        os.write(master, b"\x1b[D")   # Left: cursor between "a" and "b"
        os.write(master, b"X")        # "aXb"
        os.write(master, b"\x1b[H")   # Home: cursor at line start
        os.write(master, b"Y")        # "YaXb"
        os.write(master, b"\x1b[C")   # Right: cursor past "a"
        os.write(master, b"\x1b[D")   # Left: cursor back before "a"
        os.write(master, b"\x1b[F")   # End: cursor after "b"
        os.write(master, b"\x1b[4~")  # End (tilde form): still after "b"
        os.write(master, b"!")
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertEqual(self.final_line(output), b"YaXb!")

    def test_editor_command_line_arrows_move_between_lines(self):
        # C-J opens lines, the up arrow climbs with the column kept, and
        # the SS3 left-arrow form moves like the CSI one.
        master, process, output = self.spawn_editor()
        os.write(master, b"one")
        output += read_until(master, b"one", 5)
        os.write(master, b"\n")
        output += read_until(master, b"[....]: ", 5)
        os.write(master, b"two")
        output += read_until(master, b"two", 5)
        os.write(master, b"\x1b[A")  # Up: cursor to the end of "one"
        os.write(master, b"\x1bOD")  # Left (SS3 form): cursor after "on"
        os.write(master, b"!")
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertTrue(output.replace(b"\r\n", b"\n").rstrip()
                        .endswith("on!e\ntwo".encode()))

    def test_editor_command_eof_cancels_with_status_130(self):
        master, process, _ = self.spawn_editor()
        os.close(master)
        self.assertEqual(process.wait(timeout=5), 130)

    def test_editor_help_lists_keys(self):
        result = subprocess.run(
            [EXECUTABLE, "editor", "--help"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stderr, "")
        for keys in ("C-J", "C-A / C-E", "C-B / C-F", "C-P / C-N",
                     "arrows / Home / End", "C-K", "C-W", "C-U"):
            self.assertIn(keys, result.stdout)
        self.assertIn("status 130", result.stdout)

        short = subprocess.run(
            [EXECUTABLE, "editor", "-h"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(short.returncode, 0)
        self.assertIn("Usage: ai editor", short.stdout)

        rejected = subprocess.run(
            [EXECUTABLE, "editor", "bogus"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(rejected.returncode, 2)
        self.assertIn("Usage: ai editor", rejected.stderr)

    def test_editor_version_prints_banner(self):
        # Like --help, --version answers before the terminal check, so a
        # plain pipe works; the first line names the subcommand the way
        # "ai tui" does, and the license banner follows.
        result = subprocess.run(
            [EXECUTABLE, "editor", "--version"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stderr, "")
        self.assertTrue(result.stdout.startswith("ai editor "))
        for line in ("GPL", "NO WARRANTY"):
            self.assertIn(line, result.stdout)

    def test_control_keys_edit_within_a_line(self):
        # The C-A/C-E/C-B/C-F forms move like their arrow spellings:
        # insertions land between runes and at the line ends.
        master, process, output = self.spawn_editor()
        os.write(master, b"ab")
        output += read_until(master, b"ab", 5)
        os.write(master, b"\x02")  # C-B: cursor between "a" and "b"
        os.write(master, b"X")     # "aXb"
        os.write(master, b"\x01")  # C-A: line start
        os.write(master, b"Y")     # "YaXb"
        os.write(master, b"\x06")  # C-F: past "a"
        os.write(master, b"\x05")  # C-E: line end
        os.write(master, b"!")
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertEqual(self.final_line(output), b"YaXb!")

    def test_control_line_keys_move_between_lines(self):
        # C-P/C-N keep the column the way the up arrow does, and edits
        # made after them read back through the submitted buffer.
        master, process, output = self.spawn_editor()
        os.write(master, b"one")
        output += read_until(master, b"one", 5)
        os.write(master, b"\n")
        output += read_until(master, b"[....]: ", 5)
        os.write(master, b"two")
        output += read_until(master, b"two", 5)
        os.write(master, b"\x10")  # C-P: end of "one"
        os.write(master, b"\x02")  # C-B: before "e"
        os.write(master, b"!")     # "on!e"
        os.write(master, b"\x0e")  # C-N: down, column kept
        os.write(master, b"?")     # "two?"
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertTrue(output.replace(b"\r\n", b"\n").rstrip()
                        .endswith(b"on!e\ntwo?"))

    def test_delete_key_edits_forward_then_submits(self):
        # C-D deletes forward mid-line and, at the very end of the input,
        # submits what is typed — the shell convention. Backspace mid-line
        # redraws the tail it leaves behind.
        master, process, output = self.spawn_editor()
        os.write(master, b"abc")
        output += read_until(master, b"abc", 5)
        os.write(master, b"\x02\x02")  # before "b"
        os.write(master, b"\x7f")      # backspace kills "a": "bc"
        os.write(master, b"\x04")      # C-D kills "b": "c"
        os.write(master, b"\x05")      # C-E: end of "c"
        output += self.submit(master, process, key=b"\x04")
        self.assertEqual(process.poll(), 0)
        self.assertEqual(self.final_line(output), b"c")

    def test_delete_on_empty_input_cancels(self):
        # C-D on an empty input is EOF, not a submission: the exit is the
        # 130 cancel, not a successful empty print.
        master, process, output = self.spawn_editor()
        output += self.submit(master, process, key=b"\x04")
        self.assertEqual(process.poll(), 130)
        self.assertIn(b"[bye]", output)

    def test_interrupt_cancels_with_bye(self):
        # SIGINT aborts the blocking read through the pending-interrupt
        # check instead of being swallowed between prompt and poll.
        master, process, output = self.spawn_editor()
        os.write(master, b"partial")
        output += read_until(master, b"partial", 5)
        process.send_signal(signal.SIGINT)
        output += read_until(master, b"[bye]", 10)
        self.assertEqual(process.wait(timeout=5), 130)
        self.assertIn(b"[bye]", output)

    def test_kill_to_line_end_keeps_the_lines_below(self):
        # C-K cuts only from the cursor to the end of its line; the lines
        # below survive the kill.
        master, process, output = self.spawn_editor()
        os.write(master, b"abc")
        output += read_until(master, b"abc", 5)
        os.write(master, b"\n")
        output += read_until(master, b"[....]: ", 5)
        os.write(master, b"def")
        output += read_until(master, b"def", 5)
        os.write(master, b"\x10")  # C-P: end of "abc"
        os.write(master, b"\x02")  # C-B: before "c"
        os.write(master, b"\x0b")  # C-K: "ab" plus the lines below
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertTrue(output.replace(b"\r\n", b"\n").rstrip()
                        .endswith(b"ab\ndef"))

    def test_kill_word_back_stops_at_the_line_start(self):
        # C-W eats the trailing blanks with the word before them, but
        # never crosses the line's leading position.
        master, process, output = self.spawn_editor()
        os.write(master, b"one two  ")
        output += read_until(master, b"one two  ", 5)
        os.write(master, b"\x17")  # C-W: "two  " gone, "one " stays
        os.write(master, b"\x17")  # C-W: "one " gone too
        os.write(master, b"X")
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertEqual(self.final_line(output), b"X")

        master, process, output = self.spawn_editor()
        os.write(master, b"alpha")
        output += read_until(master, b"alpha", 5)
        os.write(master, b"\n")
        output += read_until(master, b"[....]: ", 5)
        os.write(master, b"beta")
        output += read_until(master, b"beta", 5)
        os.write(master, b"\x17")  # kills "beta" only, not past its line
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertTrue(output.replace(b"\r\n", b"\n").rstrip()
                        .endswith(b"alpha"))

    def test_clear_discards_every_line(self):
        # C-U blanks all rows — prompts included — and reprints the
        # first-line prompt, so only what is typed after it survives.
        master, process, output = self.spawn_editor()
        os.write(master, b"one")
        output += read_until(master, b"one", 5)
        os.write(master, b"\n")
        output += read_until(master, b"[....]: ", 5)
        os.write(master, b"two")
        output += read_until(master, b"two", 5)
        os.write(master, b"\n")
        output += read_until(master, b"[....]: ", 5)
        os.write(master, b"three")
        output += read_until(master, b"three", 5)
        os.write(master, b"\x15")  # C-U
        output += read_until(master, b"[Edit]: ", 5)
        os.write(master, b"fresh")
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertEqual(self.final_line(output), b"fresh")

    def test_modified_and_unknown_sequences_are_ignored(self):
        # A modified arrow (C-Left), an unmapped tilde form (Delete), and
        # an unknown SS3 final all leave the cursor and buffer alone: the
        # typed text around them must land intact.
        master, process, output = self.spawn_editor()
        os.write(master, b"ab")
        output += read_until(master, b"ab", 5)
        os.write(master, b"\x1b[1;5D")  # modified left: ignored
        os.write(master, b"\x1b[3~")    # Delete tilde form: unmapped
        os.write(master, b"\x1bOP")     # SS3 F1: unknown final
        os.write(master, b"c")
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertEqual(self.final_line(output), b"abc")

    def test_backspace_at_line_start_keeps_the_newline(self):
        # Backspace at a line start is a no-op, not a line join: the
        # newline stays and the next insertion lands at the start.
        master, process, output = self.spawn_editor()
        os.write(master, b"ab")
        output += read_until(master, b"ab", 5)
        os.write(master, b"\n")
        output += read_until(master, b"[....]: ", 5)
        os.write(master, b"cd")
        output += read_until(master, b"cd", 5)
        os.write(master, b"\x01")  # C-A: start of "cd"
        os.write(master, b"\x7f")  # no rune before it on this line
        os.write(master, b"X")     # "Xcd"
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertTrue(output.replace(b"\r\n", b"\n").rstrip()
                        .endswith(b"ab\nXcd"))

    def test_enter_from_an_upper_row_submits_the_whole_input(self):
        # Enter from anywhere steps to the last input row first, so the
        # full multiline buffer is what prints.
        master, process, output = self.spawn_editor()
        os.write(master, b"one")
        output += read_until(master, b"one", 5)
        os.write(master, b"\n")
        output += read_until(master, b"[....]: ", 5)
        os.write(master, b"two")
        output += read_until(master, b"two", 5)
        os.write(master, b"\x10")  # C-P: back to the "one" row
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertTrue(output.replace(b"\r\n", b"\n").rstrip()
                        .endswith(b"one\ntwo"))

    def test_newline_from_an_upper_row_opens_at_the_end(self):
        # C-J from an upper row moves down to the last one before opening
        # the new line, so the line lands after everything typed.
        master, process, output = self.spawn_editor()
        os.write(master, b"one")
        output += read_until(master, b"one", 5)
        os.write(master, b"\n")
        output += read_until(master, b"[....]: ", 5)
        os.write(master, b"two")
        output += read_until(master, b"two", 5)
        os.write(master, b"\x10")  # C-P: up to the "one" row
        os.write(master, b"\n")    # C-J: new line after "two"
        output += read_until(master, b"[....]: ", 5)
        os.write(master, b"three")
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertTrue(output.replace(b"\r\n", b"\n").rstrip()
                        .endswith(b"one\ntwo\nthree"))

    def test_line_up_snaps_the_column_to_a_rune_boundary(self):
        # A kept column can point into the middle of a multibyte rune;
        # the move must back it out to the rune's first byte so the next
        # insertion never splits one.
        master, process, output = self.spawn_editor()
        os.write(master, "ab你好".encode())
        output += read_until(master, "ab你好".encode(), 5)
        os.write(master, b"\n")
        output += read_until(master, b"[....]: ", 5)
        os.write(master, b"1234")
        output += read_until(master, b"1234", 5)
        os.write(master, b"\x10")  # C-P: column 4 lands inside 你
        os.write(master, b"!")
        output += self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertTrue(output.replace(b"\r\n", b"\n").rstrip()
                        .endswith("ab!你好\n1234".encode()))

    def test_editor_needs_a_terminal(self):
        # Without a tty the subcommand refuses instead of hanging on a
        # pipe it can never put into raw mode.
        result = subprocess.run(
            [EXECUTABLE, "editor"],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("error: editor needs a terminal", result.stderr)

    def test_input_too_long_cancels(self):
        # Past the buffer the reader refuses the byte, names the limit,
        # and cancels: no silent truncation, no hang.
        master, process, output = self.spawn_editor()
        deadline = time.time() + 30
        while time.time() < deadline:
            if b"input is too long" in output or process.poll() is not None:
                break
            try:
                os.write(master, b"a" * 1024)
            except OSError:
                break
            output += self.drain_available(master)
        self.assertIn(b"error: input is too long", output)
        self.assertEqual(process.wait(timeout=5), 130)
        self.assertIn(b"[bye]", output)


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
