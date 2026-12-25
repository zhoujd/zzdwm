# SPDX-License-Identifier: GPL-3.0-or-later
import fcntl
import os
import pty
import select
import signal
import struct
import subprocess
import tempfile
import termios
import time
import unicodedata
import unittest

from harness import (
    AgentHarness, EXECUTABLE, read_until, register_pty_cleanup,
    ProgressTestRunner,
)


class StrictTerminal:
    """A terminal model strict where tmux is forgiving: printable runes
    advance with auto-wrap and a pending-wrap flag, backspace never
    climbs a row, and cursor moves are CSI-only. The wrap-aware cursor
    math has to hold on exactly this model."""

    def __init__(self, columns, rows):
        self.columns = columns
        self.rows = rows
        self.row = 0
        self.column = 0
        self.pending = False
        self.grid = []
        self.carry = b""
        self.partial_escape = ""

    def feed(self, data):
        self.carry += data
        self.partial_escape += self._decode()
        text, self.partial_escape = self.partial_escape, ""
        index = 0
        while index < len(text):
            character = text[index]
            if character == "\x1b":
                if index + 1 >= len(text):
                    self.partial_escape = character
                    return
                if text[index + 1] != "[":
                    index += 2
                    continue
                index += 2
                end = index
                while end < len(text) and text[end] in "0123456789;":
                    end += 1
                if end >= len(text):
                    self.partial_escape = text[index - 2:]
                    return
                self._csi(text[index:end], text[end])
                index = end + 1
                continue
            if character == "\r":
                self.column = 0
                self.pending = False
            elif character == "\n":
                self.row += 1
                self.column = 0
                self.pending = False
            elif character == "\b":
                if self.column > 0:
                    self.column -= 1
                self.pending = False
            else:
                self._print(character)
            index += 1

    def position(self):
        # The cell the next byte would land in: a pending wrap reads
        # as the next row's first cell.
        if self.pending:
            return self.row + 1, 0
        return self.row, self.column

    def line_text(self, row):
        if row >= len(self.grid):
            return ""
        return "".join(self.grid[row]).rstrip()

    def input_base(self):
        for index, cells in enumerate(self.grid):
            if "".join(cells).startswith("[Edit]: "):
                return index
        return 0

    def _decode(self):
        for size in range(len(self.carry), 0, -1):
            try:
                text = self.carry[:size].decode("utf-8")
                self.carry = self.carry[size:]
                return text
            except UnicodeDecodeError:
                continue
        return ""

    def _rune_width(self, character):
        if unicodedata.east_asian_width(character) in ("W", "F"):
            return 2
        if unicodedata.combining(character) != 0:
            return 0
        return 1

    def _print(self, character):
        width = self._rune_width(character)
        if self.pending:
            self.row += 1
            self.column = 0
            self.pending = False
        if self.column + width > self.columns:
            self.row += 1
            self.column = 0
        while len(self.grid) <= self.row:
            self.grid.append([])
        cells = self.grid[self.row]
        while len(cells) < self.column:
            cells.append(" ")
        cells[self.column:self.column + width] = [character] + [""] * (width - 1)
        self.column += width
        if self.column >= self.columns:
            self.pending = True

    def _csi(self, parameter, final):
        count = int(parameter) if parameter.isdigit() else 1
        if count < 1:
            count = 1
        if final == "A":
            self.row = max(0, self.row - count)
            self.pending = False
        elif final == "B":
            self.row = min(self.rows - 1, self.row + count)
            self.pending = False
        elif final == "C":
            self.column = min(self.columns - 1, self.column + count)
            self.pending = False
        elif final == "D":
            self.column = max(0, self.column - count)
            self.pending = False
        elif final == "J":
            self._clear_to_end()

    def _clear_to_end(self):
        self.pending = False
        if self.row < len(self.grid):
            del self.grid[self.row][self.column:]
        while len(self.grid) > self.row + 1:
            self.grid.pop()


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

    def spawn_wrapped_editor(self, columns, rows=24):
        # A narrow pty forces wrapping inside one logical line, which
        # is the whole point: the editor must place its cursor by the
        # wrapped grid, not by one-row assumptions.
        master, slave = pty.openpty()
        fcntl.ioctl(master, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, columns, 0, 0))
        process = subprocess.Popen(
            [EXECUTABLE, "editor"],
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={"PATH": os.environ["PATH"]},
        )
        os.close(slave)
        register_pty_cleanup(self, process, master)
        return master, process

    def drain_quietly(self, master, limit=5):
        # Collect output until the pty falls quiet: the wrapped-key
        # tests below end in a cursor park, not a printable marker.
        output = b""
        deadline = time.time() + limit
        wait = 0.4
        while time.time() < deadline:
            chunk = read_until(master, b"\x00", wait)
            output += chunk
            wait = 0.12
            if not chunk:
                break
        return output

    def wrapped_session(self, columns, rows=24):
        master, process = self.spawn_wrapped_editor(columns, rows)
        terminal = StrictTerminal(columns, rows)
        terminal.feed(self.drain_quietly(master))
        return master, process, terminal

    def wrapped_send(self, master, terminal, keys):
        os.write(master, keys)
        terminal.feed(self.drain_quietly(master))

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

        # A lone argument is a file path now; with a piped stdin the
        # terminal check refuses before any UI starts (the two-argument
        # usage case is covered by rejects_extra_arguments_with_usage).
        no_tty = subprocess.run(
            [EXECUTABLE, "editor", "bogus"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(no_tty.returncode, 1)
        self.assertIn("editor needs a terminal", no_tty.stderr)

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

    def test_wrapped_home_and_end_track_visual_rows(self):
        # C-A and C-E move over the wrapped grid: at 20 columns the
        # prompt takes eight cells, twelve runes fit the first row, and
        # the end of thirty sits eighteen cells into the second — Home
        # returns to the prompt's edge, not the screen's.
        master, process, terminal = self.wrapped_session(20)
        self.wrapped_send(master, terminal, b"a" * 30)
        base = terminal.input_base()
        self.assertEqual(terminal.position(), (base + 1, 18))
        self.wrapped_send(master, terminal, b"\x01")   # C-A
        self.assertEqual(terminal.position(), (base, 8))
        self.wrapped_send(master, terminal, b"\x05")   # C-E
        self.assertEqual(terminal.position(), (base + 1, 18))
        output = self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertEqual(self.final_line(output), b"a" * 30)

    def test_wrapped_backspace_climbs_to_the_first_row(self):
        # Erasing past a row boundary climbs the visual row and blanks
        # the vacated cells: eleven runes left of thirty put the cursor
        # back on the prompt's row with the second row empty.
        master, process, terminal = self.wrapped_session(20)
        self.wrapped_send(master, terminal, b"a" * 30)
        self.wrapped_send(master, terminal, b"\x7f" * 19)
        base = terminal.input_base()
        self.assertEqual(terminal.position(), (base, 19))
        self.assertEqual(terminal.line_text(base), "[Edit]: " + "a" * 11)
        self.assertEqual(terminal.line_text(base + 1), "")
        output = self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertEqual(self.final_line(output), b"a" * 11)

    def test_wrapped_kill_reflows_the_lines_below(self):
        # C-K on a wrapped first line repaints the line below at its
        # new row and clears what the shrink vacated — the alignment
        # the row-naive backspace math never had.
        master, process, terminal = self.wrapped_session(20)
        self.wrapped_send(master, terminal, b"0123456789" * 3)
        self.wrapped_send(master, terminal, b"\n")
        self.wrapped_send(master, terminal, b"tail")
        self.wrapped_send(master, terminal, b"\x10")   # C-P: into line one
        self.wrapped_send(master, terminal, b"\x0b")   # C-K: keep "0123"
        base = terminal.input_base()
        self.assertEqual(terminal.position(), (base, 12))
        self.assertEqual(terminal.line_text(base), "[Edit]: 0123")
        self.assertEqual(terminal.line_text(base + 1), "[....]: tail")
        self.assertEqual(terminal.line_text(base + 2), "")
        output = self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertTrue(output.replace(b"\r\n", b"\n").rstrip()
                        .endswith(b"0123\ntail"))

    def test_wrapped_clear_rewrites_the_prompt(self):
        # C-U clears from the input's top row down, however many rows
        # the wrapped line spans, and reprints the first-line prompt.
        master, process, terminal = self.wrapped_session(20)
        self.wrapped_send(master, terminal, b"a" * 30)
        self.wrapped_send(master, terminal, b"\x15")   # C-U
        base = terminal.input_base()
        self.assertEqual(terminal.position(), (base, 8))
        # line_text rstrips, so the prompt survives as its own text.
        self.assertEqual(terminal.line_text(base), "[Edit]:")
        self.assertEqual(terminal.line_text(base + 1), "")
        self.wrapped_send(master, terminal, b"fresh")
        output = self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertEqual(self.final_line(output), b"fresh")

    def test_wrapped_double_width_runes(self):
        # A wide rune never splits across rows and counts two cells:
        # six fill the prompt's row exactly, the last two wrap, and
        # C-F steps by rune, landing mid-row.
        master, process, terminal = self.wrapped_session(20)
        text = "你" * 8
        self.wrapped_send(master, terminal, text.encode())
        base = terminal.input_base()
        self.assertEqual(terminal.position(), (base + 1, 4))
        self.assertEqual(terminal.line_text(base), "[Edit]: " + "你" * 6)
        self.wrapped_send(master, terminal, b"\x01")   # C-A
        self.assertEqual(terminal.position(), (base, 8))
        self.wrapped_send(master, terminal, b"\x06")   # C-F: over one rune
        self.assertEqual(terminal.position(), (base, 10))
        output = self.submit(master, process)
        self.assertEqual(process.poll(), 0)
        self.assertEqual(self.final_line(output), text.encode())


    # --- file mode: `ai editor [+LINE] FILE` as a drop-in $EDITOR ---

    def spawn_file_editor(self, path, hint=None):
        # The same thin shell as spawn_editor, plus the file arguments
        # and a real window size: the prefill echo lays text out by
        # columns, so a zero winsize would not exercise real geometry.
        args = [EXECUTABLE, "editor"]
        if hint is not None:
            args.append(hint)
        args.append(path)
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
        process = subprocess.Popen(
            args,
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={"PATH": os.environ["PATH"]},
        )
        os.close(slave)
        register_pty_cleanup(self, process, master)
        return master, process, read_until(master, b"[Edit]: ", 10)

    def run_file_editor_to_exit(self, args, timeout=10):
        # For refusals that must happen before any UI starts: no prompt
        # is expected, so drain the pty until the process is gone.
        master, slave = pty.openpty()
        process = subprocess.Popen(
            [EXECUTABLE, "editor"] + args,
            stdin=slave,
            stdout=slave,
            stderr=subprocess.STDOUT,
            env={"PATH": os.environ["PATH"]},
        )
        os.close(slave)
        register_pty_cleanup(self, process, master)
        output = b""
        deadline = time.time() + timeout
        while process.poll() is None and time.time() < deadline:
            output += self.drain_available(master)
        output += self.drain_available(master)
        process.wait(timeout=5)
        return output, process.returncode

    def test_file_mode_round_trips_byte_for_byte(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "note.txt")
            original = b"first line\n\xc3\xa9 tail, no trailing newline"
            with open(path, "wb") as handle:
                handle.write(original)
            os.chmod(path, 0o600)
            master, process, _ = self.spawn_file_editor(path)
            os.write(master, b"!")
            self.submit(master, process)
            self.assertEqual(process.wait(timeout=5), 0)
            with open(path, "rb") as handle:
                self.assertEqual(handle.read(), original + b"!")
            self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)

    def test_file_mode_abort_leaves_file_untouched(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "note.txt")
            with open(path, "wb") as handle:
                handle.write(b"keep me\n")
            master, process, _ = self.spawn_file_editor(path)
            os.write(master, b"doomed edits")
            # The harness pty is not the child's controlling terminal, so
            # a literal \x03 is not ISIG-mapped; deliver SIGINT directly,
            # exactly what a real terminal's line discipline would do.
            process.send_signal(signal.SIGINT)
            read_until(master, b"[bye]", 10)
            self.assertEqual(process.wait(timeout=5), 130)
            with open(path, "rb") as handle:
                self.assertEqual(handle.read(), b"keep me\n")

    def test_file_mode_missing_file_is_created_on_accept_only(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "fresh.txt")
            # Abort: nothing on disk, not even an empty file.
            master, process, _ = self.spawn_file_editor(path)
            os.write(master, b"scraps")
            # Same non-controlling-pty caveat: signal instead of \x03.
            process.send_signal(signal.SIGINT)
            read_until(master, b"[bye]", 10)
            self.assertEqual(process.wait(timeout=5), 130)
            self.assertFalse(os.path.exists(path))
            # Accept: the file appears with exactly what was typed.
            master, process, _ = self.spawn_file_editor(path)
            os.write(master, b"made")
            self.submit(master, process)
            self.assertEqual(process.wait(timeout=5), 0)
            with open(path, "rb") as handle:
                self.assertEqual(handle.read(), b"made")

    def test_file_mode_line_hint_starts_the_cursor_on_that_line(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "poem.txt")
            with open(path, "wb") as handle:
                handle.write(b"one\ntwo\n")
            master, process, first = self.spawn_file_editor(path, hint="+2")
            first += read_until(master, b"two", 5)
            text = first.replace(b"\r\n", b"\n")
            self.assertIn(b"[Edit]: one", text)
            self.assertIn(b"[....]: two", text)
            os.write(master, b"X")
            self.submit(master, process)
            self.assertEqual(process.wait(timeout=5), 0)
            with open(path, "rb") as handle:
                self.assertEqual(handle.read(), b"one\nXtwo\n")

    def test_file_mode_line_hint_past_eof_clamps_to_the_end(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "poem.txt")
            with open(path, "wb") as handle:
                handle.write(b"a\nb\n")
            master, process, _ = self.spawn_file_editor(path, hint="+99")
            os.write(master, b"Z")
            self.submit(master, process)
            self.assertEqual(process.wait(timeout=5), 0)
            with open(path, "rb") as handle:
                self.assertEqual(handle.read(), b"a\nb\nZ")

    def test_file_mode_zero_line_hint_is_accepted(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "poem.txt")
            with open(path, "wb") as handle:
                handle.write(b"a\nb\n")
            master, process, _ = self.spawn_file_editor(path, hint="+0")
            self.submit(master, process)
            self.assertEqual(process.wait(timeout=5), 0)
            with open(path, "rb") as handle:
                self.assertEqual(handle.read(), b"a\nb\n")

    def test_file_mode_refuses_oversize_files_before_the_ui(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "big.bin")
            payload = b"x" * (64 * 1024 + 1)
            with open(path, "wb") as handle:
                handle.write(payload)
            output, status = self.run_file_editor_to_exit([path])
            self.assertEqual(status, 1)
            self.assertIn(b"error", output)
            self.assertNotIn(b"[Edit]:", output)
            with open(path, "rb") as handle:
                self.assertEqual(handle.read(), payload)

    def test_file_mode_refuses_nul_bytes_and_invalid_utf8(self):
        with tempfile.TemporaryDirectory() as directory:
            for payload in (b"nul\x00byte", b"bad\xffutf8"):
                path = os.path.join(directory, "broken.bin")
                with open(path, "wb") as handle:
                    handle.write(payload)
                output, status = self.run_file_editor_to_exit([path])
                self.assertEqual(status, 1)
                self.assertIn(b"error", output)
                self.assertNotIn(b"[Edit]:", output)
                with open(path, "rb") as handle:
                    self.assertEqual(handle.read(), payload)
                os.unlink(path)

    def test_file_mode_rejects_extra_arguments_with_usage(self):
        with tempfile.TemporaryDirectory() as directory:
            paths = []
            for name in ("a.txt", "b.txt"):
                path = os.path.join(directory, name)
                with open(path, "wb") as handle:
                    handle.write(b"x")
                paths.append(path)
            output, status = self.run_file_editor_to_exit(paths)
            self.assertEqual(status, 2)
            self.assertIn(b"usage", output.lower())

    def test_no_arguments_still_edits_the_prompt_buffer(self):
        master, process, _ = self.spawn_editor()
        os.write(master, b"regression")
        output = self.submit(master, process)
        self.assertEqual(process.wait(timeout=5), 0)
        self.assertEqual(self.final_line(output), b"regression")


if __name__ == "__main__":
    unittest.main(testRunner=ProgressTestRunner)
