#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Pin linter: keeps TODO anchors and test message pins fresh.

Run by ``make test`` (as the ``test-lint`` target, first in line) and on
its own as ``python3 test/lint_pins.py``. Pure source read: no binary,
no fixtures, no network, seconds.

1. Anchor liveness. Every ``name.c:123`` or ``name.c:123-456`` citation
   in TODO/*.md must resolve to a file in the agent tree (the agent
   directory itself, or test/ for the Python sources) and its range end
   must stay within that file. In-range is enough; the cited symbol is
   not verified, so a red lint is always a real stale anchor.

2. Message-pin freshness. Every string constant in an assertIn /
   assertNotIn / assertEqual call in test_agent.py and test_lisp.py --
   including constants nested in wrappers such as stdout.count(...) --
   that carries an agent-output marker must still match a string
   constant in the C sources: either a substring of one, or a prefix of
   a render of one, with the conversion specs standing in as wildcards
   -- %s as any text, %c as one character, and the integer and float
   specs as digit runs, so an argument can never stand in for label
   text. Adjacent C literals are joined the way the compiler joins
   them and both sides are unescaped, so the Python/C equivalence the
   pins rely on is checked exactly as the sources spell it.

Legitimate misses are allowlisted below with one-line reasons. An
allowlist entry that no longer suppresses a finding -- or that
suppresses nothing at all -- is itself a failure, so the lists cannot
outlive their reasons.
"""

import ast
import glob
import os
import re
import shutil
import sys
import tempfile

AGENT_DIR = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))

# Agent-output markers: a test literal carrying one is a message pin.
MARKERS = ("Error: ", "error: ", "usage: ", "Usage: ", "[AI ",
           "[plugin", "[usage", "[trusted", "[job", "[You]", "[patch",
           "[undo", "[memory")

ASSERT_METHODS = ("assertIn", "assertNotIn", "assertEqual")

TEST_FILES = ("test/python/test_agent.py", "test/python/test_session.py",
              "test/python/test_tools.py", "test/python/test_jobs.py",
              "test/python/test_steering.py", "test/python/test_tui.py",
              "test/python/test_memory.py", "test/python/test_lisp.py")

CITE_RE = re.compile(r"\b([A-Za-z0-9_./-]+\.(?:c|h|py|md|sh|l)):(\d+)(?:-(\d+))?\b")

# printf conversion specs, stood up as wildcards when matching pins.
SPEC_RE = re.compile(r"%(?:[-+ #0]|\d|\*|\.|hh|h|ll|l|L|z|j|t)*[diouxXeEfgGaAcsp]")

# A bracketed label such as [AI reads file]: the unit a label pin pins.
BRACKET_RE = re.compile(r"\[[^\][\r\n]{1,60}\]")

ESC_MAP = {"n": "\n", "t": "\t", "r": "\r", "\\": "\\", '"': '"',
           "'": "'", "a": "\a", "b": "\b", "f": "\f", "v": "\v",
           "?": "?", " ": " "}

ALLOWED_PINS = {
    # Empty for now: the %s wildcard in a render-prefix match already
    # covers the TUI row-delete escape that frames transport.c's
    # "error: receive response: %s" line, so no pin needs an escape
    # hatch. Add {pin: one-line reason} entries only for pins that are
    # legitimately unmatchable; an entry that suppresses nothing is
    # itself a finding.
}

ALLOWED_CITES = {
    ("TODO/roadmap.md", "file.c:123"):
        "quoted example of the anchor syntax in prose, not a citation",
    ("TODO/add-pin-lint.md", "file.c:123"):
        "quoted example of the anchor syntax in the brief itself",
}


def unescape(text):
    """Resolve C escape sequences in a string literal's raw contents."""
    out, i, n = [], 0, len(text)
    while i < n:
        ch = text[i]
        if ch != "\\" or i + 1 >= n:
            out.append(ch)
            i += 1
            continue
        nxt = text[i + 1]
        if nxt == "x":
            j = i + 2
            while j < n and j < i + 4 and text[j] in "0123456789abcdefABCDEF":
                j += 1
            out.append(chr(int(text[i + 2:j] or "0", 16) & 0xFF))
            i = j
        elif nxt in "01234567":
            j = i + 1
            while j < n and j < i + 4 and text[j] in "01234567":
                j += 1
            out.append(chr(int(text[i + 1:j], 8) & 0xFF))
            i = j
        else:
            out.append(ESC_MAP.get(nxt, nxt))
            i += 2
    return "".join(out)


def c_constants(text):
    """String constants of one C translation unit.

    Adjacent literals (only whitespace or comments between them) are
    joined the way the compiler joins them, so a pin split across two
    C string literals still matches. Comments are skipped so a literal
    in one is never stitched to code.
    """
    consts, gap, i, n = [], True, 0, len(text)
    while i < n:
        ch = text[i]
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                i += 1
        elif ch == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                i += 1
            i += 2
        elif ch == '"':
            i += 1
            buf = []
            while i < n and text[i] != '"':
                if text[i] == "\\" and i + 1 < n and text[i + 1] == "\n":
                    i += 2  # line splice inside a literal
                    continue
                if text[i] == "\\" and i + 1 < n:
                    buf.append(text[i])
                    buf.append(text[i + 1])
                    i += 2
                    continue
                if text[i] == "\n":
                    break  # unterminated; drop it rather than run on
                buf.append(text[i])
                i += 1
            i += 1
            literal = unescape("".join(buf))
            if gap and consts:
                consts[-1] += literal
            else:
                consts.append(literal)
            gap = True
        elif ch == "'":
            i += 1
            while i < n and text[i] != "'":
                if text[i] == "\\":
                    i += 1
                i += 1
            i += 1
            gap = False
        elif ch.isspace():
            i += 1
        else:
            i += 1
            gap = False
    return consts


def build_corpus(root):
    """All string constants of the C sources under root, %% folded to %."""
    consts = []
    for path in sorted(glob.glob(os.path.join(root, "*.c"))):
        with open(path, encoding="utf-8", errors="replace") as fh:
            consts.extend(c_constants(fh.read()))
    return [c.replace("%%", "%") for c in consts]


def parse_elems(const):
    """Split a printf format constant into literal and argument parts.

    Returns ("lit", text) for the literal runs and ("arg", kind) for
    the conversion specs, with kind one of "str", "chr", "int", "num".
    %% was already folded to % by the corpus builder, so only real
    specs are left to find.
    """
    elems, pos = [], 0
    for m in SPEC_RE.finditer(const):
        if m.start() > pos:
            elems.append(("lit", const[pos:m.start()]))
        conv = m.group(0)[-1]
        if conv == "s":
            elems.append(("arg", "str"))
        elif conv == "c":
            elems.append(("arg", "chr"))
        elif conv in "eEfgGaA":
            elems.append(("arg", "num"))
        else:
            elems.append(("arg", "int"))
        pos = m.end()
    if pos < len(const):
        elems.append(("lit", const[pos:]))
    return elems


def render_prefix_match(pin, elems):
    """True when pin is a prefix of some render of the format string.

    %s matches any text, %c one character, and the integer and float
    specs digit runs only -- so an argument can never stand in for
    label text and a drifted word after a %d still fails. The match may
    stop anywhere: after an element, part-way through a literal, or
    part-way through an argument, which is what assertIn sees when a
    test pins a line without its trailing newline. The pin may begin
    anywhere inside a literal, never inside an argument, whose text the
    source does not determine.
    """

    def rec(pi, ei, off):
        if pi == len(pin):
            return True
        if ei == len(elems):
            return False
        kind, val = elems[ei]
        if kind == "lit":
            lit = val[off:]
            limit = min(len(pin) - pi, len(lit))
            c = 0
            while c < limit and pin[pi + c] == lit[c]:
                c += 1
            if c == len(pin) - pi:
                return True          # the pin ends inside this literal
            if c == len(lit):
                return rec(pi + len(lit), ei + 1, 0)
            return False             # pin and literal disagree
        if val == "str":
            # The argument is any text, so any split of what is left of
            # the pin -- all of it, or nothing at all -- may be it.
            for take in range(len(pin) - pi, -1, -1):
                if rec(pi + take, ei + 1, 0):
                    return True
            return False
        if val == "chr":
            return rec(pi + 1, ei + 1, 0)
        chars = "0123456789abcdefABCDEFx" if val == "int" else "0123456789.eE+-"
        j = pi + 1 if pin[pi] == "-" else pi
        run = j
        while j < len(pin) and pin[j] in chars:
            j += 1
        if j == run:                 # not inside an argument render
            return False
        return rec(j, ei + 1, 0)

    first = pin[0]
    for ei, (kind, val) in enumerate(elems):
        if kind != "lit":
            continue
        for off in range(len(val)):
            if val[off] == first and rec(0, ei, off):
                return True
    return False


def pin_matches(pin, corpus, parsed):
    """True if pin is a substring of a constant or a prefix of a render.

    corpus holds the raw constants and parsed their element lists, in
    the same order. A pin whose marker is a bracketed label also passes
    when the whole bracket group is a substring of some constant: tests
    pin labels amid pty echo noise and ahead of data the C prints
    separately through print_labeled_data, so the group is what the
    source actually pins and the surrounding text is framing.
    """
    if not pin:
        return False
    for const in corpus:
        if pin in const:
            return True
    for elems in parsed:
        if render_prefix_match(pin, elems):
            return True
    for group in BRACKET_RE.findall(pin):
        if any(group in const for const in corpus):
            return True
    return False


def collect_pins(root):
    """Marked string constants in the assert* calls of the test files."""
    pins = []
    for rel in TEST_FILES:
        path = os.path.join(root, rel)
        if not os.path.isfile(path):
            continue
        with open(path, encoding="utf-8") as fh:
            tree = ast.parse(fh.read())
        for node in ast.walk(tree):
            if (isinstance(node, ast.Call)
                    and isinstance(node.func, ast.Attribute)
                    and node.func.attr in ASSERT_METHODS):
                for sub in ast.walk(node):
                    if (isinstance(sub, ast.Constant)
                            and isinstance(sub.value, (str, bytes))):
                        text = sub.value
                        if isinstance(text, bytes):
                            text = text.decode("latin-1")
                        if any(marker in text for marker in MARKERS):
                            pins.append((rel, sub.lineno, text))
    return pins


def resolve_target(root, base):
    for cand in (base, os.path.join("test", base),
                 os.path.join("test", "python", base)):
        path = os.path.join(root, cand)
        if os.path.isfile(path):
            return path
    return None


def line_count(path):
    with open(path, encoding="utf-8", errors="replace") as fh:
        return sum(1 for _ in fh)


def anchor_problem(root, cite, base, start, end):
    """Error string for a citation, or None when it is healthy."""
    target = resolve_target(root, base)
    if target is None:
        return "citation %s: no such file in the agent tree" % cite
    total = line_count(target)
    if end < start:
        return "citation %s: reversed range" % cite
    if end > total:
        return "citation %s: past EOF of %s (%d lines)" % (cite, base, total)
    return None


def check_anchors(root):
    findings, stats, consumed = [], {"cites": 0}, set()
    for path in sorted(glob.glob(os.path.join(root, "TODO", "*.md"))):
        rel = "TODO/" + os.path.basename(path)
        with open(path, encoding="utf-8", errors="replace") as fh:
            lines = fh.readlines()
        for lineno, line in enumerate(lines, 1):
            for m in CITE_RE.finditer(line):
                cite = m.group(0)
                start = int(m.group(2))
                end = int(m.group(3)) if m.group(3) else start
                problem = anchor_problem(root, cite, m.group(1), start, end)
                if (rel, cite) in ALLOWED_CITES:
                    if problem is None:
                        findings.append(
                            (rel, lineno, "allowlist citation %s no longer needed" % cite))
                    else:
                        consumed.add((rel, cite))
                    continue
                stats["cites"] += 1
                if problem:
                    findings.append((rel, lineno, problem))
    return findings, stats, consumed


def check_pins(root):
    corpus = build_corpus(root)
    parsed = [parse_elems(const) for const in corpus]
    findings, stats, consumed = [], {"pins": 0}, set()
    for rel, lineno, text in collect_pins(root):
        matches = pin_matches(text, corpus, parsed)
        if text in ALLOWED_PINS:
            if matches:
                findings.append(
                    (rel, lineno, "allowlist pin %r no longer needed" % text))
            else:
                consumed.add(text)
            continue
        stats["pins"] += 1
        if not matches:
            findings.append(
                (rel, lineno, "message pin no longer matches any C string constant: %r" % text))
    return findings, stats, consumed


def run_checks(root):
    findings = []
    cite_findings, cite_stats, cites_consumed = check_anchors(root)
    pin_findings, pin_stats, pins_consumed = check_pins(root)
    findings.extend(cite_findings)
    findings.extend(pin_findings)
    stats = {"cites": cite_stats["cites"], "pins": pin_stats["pins"]}
    for pin in sorted(set(ALLOWED_PINS) - pins_consumed):
        findings.append(("lint_pins.py", 0, "allowlist pin %r suppresses nothing; delete it" % pin))
    for cite in sorted(set(ALLOWED_CITES) - cites_consumed):
        findings.append(("lint_pins.py", 0, "allowlist citation %r suppresses nothing; delete it" % (cite,)))
    return findings, stats, pins_consumed, cites_consumed


def self_test():
    corpus = ["[AI request active]", "error: cannot open %s\n",
              "[job %d started] log: %s\n",
              "\n[AI reads file]: ",
              "Error: task_state: task %d: dependency %d does not "
              "exist; add that task first or use replace\n"]
    parsed = [parse_elems(const) for const in corpus]
    # A pin may stop before the trailing newline, leaving the argument
    # text to the %s wildcard; part-way through the literal after a %d;
    # or right after the label.
    assert pin_matches("error: cannot open missing.txt\n", corpus, parsed)
    assert pin_matches("error: cannot open missing.txt", corpus, parsed)
    assert pin_matches("[job 1 started]", corpus, parsed)
    assert pin_matches("[job 7 started] log: /tmp/x\n", corpus, parsed)
    assert pin_matches("Error: task_state: task 1: dependency 9 does not "
                       "exist; add that task first or use replace",
                       corpus, parsed)
    # A pin may begin mid-literal, as assertIn on a fragment does.
    assert pin_matches("log: /tmp/x", corpus, parsed)
    # A label pin passes amid pty noise and ahead of data the C prints
    # separately, because the bracket group itself is what is pinned.
    assert pin_matches("[AI reads file]: notes.txt", corpus, parsed)
    assert pin_matches("abcdef[AI request active]", corpus, parsed)
    assert pin_matches("abcdef\n[AI request active]", corpus, parsed)
    # Drifted label text fails, and a digit spec cannot swallow a label.
    assert not pin_matches("[AI request inactiv]", corpus, parsed)
    assert not pin_matches("abcdef[AI request inactiv]", corpus, parsed)
    assert not pin_matches("[AI reads filez]: notes.txt", corpus, parsed)
    assert not pin_matches("error: cannot create missing.txt", corpus, parsed)
    assert not pin_matches("error: cannot openx missing.txt", corpus, parsed)
    assert not pin_matches("[job stopped] log:", corpus, parsed)
    assert not pin_matches("[job 1 stopped] log: /tmp/x", corpus, parsed)
    assert not pin_matches("[You]", corpus, parsed)
    assert not pin_matches("", corpus, parsed)

    # End-to-end on a scratch tree: a past-EOF anchor and a mutated
    # message pin must both be flagged; a fresh anchor and a live pin
    # must stay silent. The scratch tree is removed afterwards.
    root = tempfile.mkdtemp(prefix=".lint-pins-selftest-", dir=AGENT_DIR)
    saved_pins, saved_cites = dict(ALLOWED_PINS), dict(ALLOWED_CITES)
    # The scratch tree has no allowlisted misses, so the real lists
    # must be set aside: an unused allowlist entry is itself a finding
    # and would otherwise pollute this check.
    ALLOWED_PINS.clear()
    ALLOWED_CITES.clear()
    try:
        os.makedirs(os.path.join(root, "TODO"))
        os.makedirs(os.path.join(root, "test", "python"))
        with open(os.path.join(root, "x.c"), "w") as fh:
            fh.write('static const char *msg = "[AI request active]";\n\n\n\n\n')
        with open(os.path.join(root, "TODO", "scratch.md"), "w") as fh:
            fh.write("Stale anchor: x.c:99. Fresh anchor: x.c:2.\n")
        with open(os.path.join(root, "test", "python", "test_agent.py"), "w") as fh:
            fh.write("class T:\n"
                     "    def test_pins(self):\n"
                     "        self.assertIn('[AI request bogus]', out)\n")
        findings, _stats, _pc, _cc = run_checks(root)
        assert len(findings) == 2, findings
        assert "past EOF" in findings[0][2], findings
        assert "no longer matches" in findings[1][2], findings
        # An allowlisted pin suppresses its finding, and an allowlist
        # entry that suppresses nothing is itself a finding.
        ALLOWED_PINS["[AI request bogus]"] = "scratch pin: suppression"
        findings, _stats, _pc, _cc = run_checks(root)
        assert len(findings) == 1, findings
        assert "past EOF" in findings[0][2], findings
        ALLOWED_PINS.clear()
        ALLOWED_PINS["[no such pin anywhere]"] = "scratch pin: hygiene"
        findings, _stats, _pc, _cc = run_checks(root)
        assert len(findings) == 3, findings
        assert "suppresses nothing" in findings[2][2], findings
    finally:
        # The probe entries added above must not leak into the real
        # run, so restore by clearing first: update() only adds keys.
        ALLOWED_PINS.clear()
        ALLOWED_PINS.update(saved_pins)
        ALLOWED_CITES.clear()
        ALLOWED_CITES.update(saved_cites)
        shutil.rmtree(root)
    print("lint_pins.py: self-test ok")


def main():
    self_test()
    findings, stats, pins_consumed, cites_consumed = run_checks(AGENT_DIR)
    if findings:
        for rel, lineno, message in findings:
            print("lint_pins.py: %s:%d: %s" % (rel, lineno, message))
        print("lint_pins.py: FAIL (%d finding(s))" % len(findings))
        return 1
    print("lint_pins.py: OK (%d anchors, %d message pins, %d allowlisted)"
          % (stats["cites"], stats["pins"],
             len(pins_consumed) + len(cites_consumed)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
