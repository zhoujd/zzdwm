#!/usr/bin/env python3
"""A key typed during a Lisp evaluation interrupts it: an endless
tail-recursive loop ends with the host-interrupted error (not heap
exhaustion), the queued key still executes, and the editor stays
responsive enough to evaluate again and quit cleanly."""

import os
import time

from common import check, drain, finish, fixture, save_quit, spawn

path = fixture("spin.txt", b"lisp\n")

p, fd = spawn(path)
out = drain(fd)

# Endless tail recursion: unlike (while t t), it allocates nothing per
# iteration, so only the step hook's typeahead check can end it.
os.write(fd, b"\x1bx")                   # M-X: execute-named-command
os.write(fd, b"eval-lisp\r")
os.write(fd, b"(progn (defun spin () (spin)) (spin))\r")
time.sleep(1.0)                          # let the evaluation get spinning
os.write(fd, b"\x07")                    # C-G: typeahead during the eval
out = drain(fd, 3.0)
check(b"evaluation interrupted by host" in out,
      "typed key interrupts the running evaluation")
check(b"out of memory" not in out,
      "the loop ended by interrupt, not heap exhaustion")

# The editor must still work: a short evaluation prints its result.
os.write(fd, b"\x1bx")
os.write(fd, b"eval-lisp\r")
os.write(fd, b"(+ 40 2)\r")
out = drain(fd)
check(b"42" in out, "editor evaluates again after the interrupt")

# The interrupted C-G unwound as an abort, not as buffer text.
rc = save_quit(p, fd)
check(rc == 0, "quit after interrupt exits cleanly (rc=%r)" % rc)
content = open(path, "rb").read()
check(content == b"lisp\n",
      "buffer untouched (got %r)" % content)

finish()
