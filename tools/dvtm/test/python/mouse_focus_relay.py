#!/usr/bin/env python3
"""The mouse relay follows the focused window, as in screen, whose
foreground window owns the mouse: only a FOCUSED tracking client arms
the outer terminal, so while a background client tracks, the outer
terminal is disarmed and keeps its native selection and scrollback.
Focusing the tracker re-arms the relay; focusing away disarms it again
(1002l), and mouse reports over the background tracker reach no client.
Needs me in ../../../MicroEMACS for its toggle-mouse; me scrolls on a
relayed wheel, so its view position tells whether the relay fired."""


import fcntl
import os
import pty
import select
import struct
import termios
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DVTM = os.path.join(HERE, "..", "..", "dvtm")
ME = os.path.join(HERE, "..", "..", "..", "MicroEMACS", "me")
MOD = b"\x1c"                          # CTRL('\') — dvtm's MOD key
REDRAW = MOD + b"\x0c"                 # MOD+CTRL('L'): full repaint
MX = b"\x1bxtoggle-mouse\r"            # me: toggle-mouse
ROWS, COLS = 60, 120
ON_1002 = b"\x1b[?1002h"
OFF_1002 = b"\x1b[?1002l"
OFF_1000 = b"\x1b[?1000l"


def drain(fd, timeout=1.0):
    out = b""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        r, _, _ = select.select([fd], [], [], 0.1)
        if r:
            try:
                chunk = os.read(fd, 65536)
            except OSError:
                break
            if not chunk:
                break
            out += chunk
    return out


def check(cond, what):
    print(("PASS " if cond else "FAIL ") + what)
    if not cond:
        raise SystemExit(1)


if not os.access(DVTM, os.X_OK) or not os.access(ME, os.X_OK):
    print("SKIP: no dvtm or me binary; run make in tools/dvtm and "
          "build.sh in tools/MicroEMACS")
    raise SystemExit(0)


def wheel(button, col, row):
    """X10 wheel report as st sends it: \e[M + 32-based, 1-based cell."""
    return b"\x1b[M" + bytes([32 + button, 32 + col, 32 + row])


def top(out):
    """The lowest-numbered file row a repaint streamed: me's view top."""
    first = None
    i = 0
    while i < len(out):
        if out[i:i + 4] == b"line":
            j = i + 4
            while j < len(out) and out[j:j + 1].isdigit():
                j += 1
            # "lines.txt" in the mode line matches "line" alone; only
            # numbered rows count
            if j > i + 4 and (first is None or out[i:j] < first):
                first = out[i:j]
            i = j
        else:
            i += 1
    return first


pid, fd = pty.fork()
if pid == 0:
    os.environ["TERM"] = "st-256color"
    os.environ["LANG"] = "en_US.UTF-8"
    os.execv(DVTM, [DVTM])
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))
drain(fd, 2.0)

with tempfile.TemporaryDirectory(prefix="dvtm-focus-") as directory:
    path = os.path.join(directory, "lines.txt")
    with open(path, "w") as output_file:
        output_file.write("".join("line%03d wxyz\n" % i for i in range(400)))

    try:
        os.write(fd, MOD + b"t")       # tile: tag 1 starts fullscreen
        drain(fd, 0.5)
        os.write(fd, ME.encode() + b" " + path.encode() + b"\r")
        drain(fd, 3.0)
        os.write(fd, MX)               # me: mouse reporting on
        out = drain(fd, 1.5)
        check(ON_1002 in out,
              "a focused tracking client arms the relay (1002h)")

        # me is the stack window on the right: tile master is the shell
        # create() just focused, at columns 60..118
        ME_CELL = (91, 31)             # 1-based, inside me's region
        os.write(fd, wheel(65, *ME_CELL))   # wheel down: relayed
        drain(fd, 1.0)
        os.write(fd, REDRAW)
        out = drain(fd, 1.0)
        scrolled = top(out)
        check(scrolled is not None and scrolled != b"line000",
              "the wheel relay scrolls the focused tracker (" +
              (scrolled or b"?").decode() + ")")

        os.write(fd, MOD + b"c")       # create a shell: it takes focus
        out = drain(fd, 1.5)
        check(OFF_1002 in out or OFF_1000 in out,
              "focusing away disarms the relay (1002l)")

        os.write(fd, REDRAW)           # me's view must hold still
        before = top(drain(fd, 1.0))
        os.write(fd, wheel(64, *ME_CELL))   # wheel up over background me
        drain(fd, 1.0)
        os.write(fd, REDRAW)
        after = top(drain(fd, 1.0))
        check(before == after,
              "a wheel over the background tracker reaches no client")

        os.write(fd, MOD + b"2")       # focus me again
        out = drain(fd, 1.0)
        check(ON_1002 in out,
              "focusing the tracker re-arms the relay (1002h)")

        os.write(fd, wheel(64, *ME_CELL))   # wheel up: relayed again
        drain(fd, 1.0)
        os.write(fd, REDRAW)
        out = drain(fd, 1.0)
        check(top(out) == b"line000",
              "the wheel relay scrolls the refocused tracker back")
    finally:
        os.kill(pid, 15)
        os.waitpid(pid, 0)

print("RESULT: all passed")
