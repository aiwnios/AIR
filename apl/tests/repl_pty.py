"""Integration tests for the shipped interactive editor. No terminal emulator required."""
import errno
import json
import re
from pathlib import Path
import fcntl
import os
import pty
import select
import struct
import subprocess
import sys
import termios
import time

START = b"\x1b[?2004h"
STOP = b"\x1b[?2004l"


def main(exe):
    master, slave = pty.openpty()
    original = termios.tcgetattr(slave)

    def resize(cols):
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, cols, 0, 0))

    resize(80)
    child = subprocess.Popen([exe], stdin=slave, stdout=slave, stderr=slave)
    pending = bytearray()

    def until(needle):
        deadline = time.monotonic() + 8
        while needle not in pending:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([master], [], [], remaining)[0]:
                raise AssertionError(("waiting for", needle, bytes(pending[-500:])))
            try:
                chunk = os.read(master, 16384)
            except OSError as e:
                if e.errno != errno.EIO:
                    raise
                chunk = b""
            if not chunk:
                raise AssertionError(("closed while waiting for", needle))
            pending.extend(chunk)
        end = pending.index(needle) + len(needle)
        out = bytes(pending[:end]); del pending[:end]
        return out

    def execute(keys, expected):
        os.write(master, keys + b"\r")
        until(STOP)
        output = until(START).replace(b"\r", b"")
        assert b"\n" + expected + b"\n" in output, (keys[:80], output[-500:])

    try:
        until(START)
        execute(b"12\x1bOD+", b"3")                         # SS3 Left
        execute(b"4+25\x1b[1~\x1b[3~6\x1b[4~\x7f", b"8")
        execute(b"5+\x1b[1;8z1", b"6")                    # unknown CSI
        execute(b"12\x1b\x0342", b"42")                   # ESC must not swallow cancel
        execute(b"2+4\x01\x06\x10\x0e0", b"24")          # edited draft restored
        execute(b"2 + 5\x1b[1;5D\x0b8", b"10")             # Ctrl-left, kill suffix
        execute(b"2 + 55\x179", b"11")                      # Ctrl-W
        execute("⌽1 2".encode() + b"\x1b[H\x04", b"1 2")   # UTF-8 delete at cursor
        execute(b"9\x1b[200~ +\r\n 4\x1b[201~", b"13")    # pasted CR/LF does not submit
        execute(b"'\x1b[200~iota rho\x1b[201~'", b"iota rho")  # no glyph conversion
        execute(b"2+\x1b[200~" + b"1"*4100 + b"\x1b[201~3", b"5")  # all-or-nothing
        execute(b"'iota rho '", b"iota rho ")
        execute(b"'don''t take '", b"don't take ")
        # Browse without ever submitting a draft. Current-token replacement
        # must preserve the untouched suffix, grouping and the old Tab binding.
        os.write(master, b"mean")
        until(b"APLcart: Arithmetic mean")
        os.write(master, b"\x07")
        until(b"1/30 matches")
        until(b"Arithmetic mean")
        os.write(master, b"\x15")
        until(b"30/30 matches")
        os.write(master, b"nosuchidiom")
        until(b"No matches")
        os.write(master, b"\x15dot product")
        until(b"Insert: (1 2 3" + "+.×".encode() + b"4 5 6)")
        os.write(master, b"\r")
        until(b"\x1b[?1049l")
        execute(b"+1", b"33")
        # Case folding, middle-of-line seed replacement, UTF-8 glyph query,
        # clearing the query, moving the selection and cancel/escape replay.
        execute(b"8+MEAN-1\x02\x02\x07\r", b"12")
        os.write(master, b"2+\x07" + "⌈".encode())
        until("⌈/N".encode())
        os.write(master, b"\x7f")
        until(b"30/30 matches")
        os.write(master, b"\x1b[B\r")
        until(b"\x1b[?1049l")
        execute(b"", b"7")
        execute(b"5+\x07average\x1b4", b"9")
        execute(b"6+\x07nothing\x073", b"9")
        execute("N←9 12 18 ⋄ 0".encode(), b"0")
        execute(b"mean\x07\t", b"13")              # Tab in palette inserts a named template
        execute(b"iota\t3", b"1 2 3")               # Tab outside still converts a glyph
        # Bracketed paste into the palette is text, not navigation/submission.
        execute(b"2+\x07\x1b[200~dot\r\nproduct\x1b[201~\r", b"34")
        execute(b"'\x1b[200~x\x07y\x1b[201~'", b"xy")
        # Stop/redraw and explicit Enter must remain separate from inserting.
        os.write(master, b"\x07trace")
        until(b"Matrix trace")
        os.write(master, b"\x1b")
        until(b"\x1b[?1049l")
        execute(b"3+9", b"12")
        # The full source catalogue is a distinct, read-only view. A result
        # absent from the vetted subset can be inspected but cannot be inserted,
        # even by pressing the insertion keys used by the examples palette.
        os.write(master, b"2+\x07levenshtein")
        until(b"No matches")
        os.write(master, b"\x12")
        until(b"1/3770 matches (read-only)")
        until(b"#1625 Levenshtein distance")
        os.write(master, b"\r")
        until(b"Source row #1625 (reference only)")
        until(b"dfns.dist")
        os.write(master, b"\t\r\x15")
        until(b"3770/3770 matches (read-only)")
        os.write(master, b"#469\r")
        until(b"Source row #469 (reference only)")
        until(b"[syntax not distributed]")
        os.write(master, b"\x15" + "⎕JSON".encode())
        until(b"#328 Convert JSON text to APL array")
        os.write(master, b"\x15#1055\r")
        until(b"Source row #1055 (reference only)")
        until(b"Reference entry (text omitted)")
        os.write(master, b"\x15" + "⌽⍛≡".encode())
        until(b"#667 Is Dv a palindrome?")
        os.write(master, b"\x15\x12")
        until(b"30/30 matches")
        os.write(master, b"\x07")
        until(b"\x1b[?1049l")
        execute(b"4", b"6")
        resize(18)
        execute(b"  " * 22 + b"39+3", b"42")
        os.write(master, b"\x04")
        until(STOP)
        assert child.wait(timeout=4) == 0
        assert termios.tcgetattr(slave) == original, "terminal modes not restored"
    finally:
        if child.poll() is None: child.kill(); child.wait()
        os.close(slave); os.close(master)
    batch = subprocess.run([exe], input=b"6*7\n", capture_output=True, check=True)
    assert batch.stdout.strip() == b"42" and b"\x1b" not in batch.stdout + batch.stderr
    # Every inserted literal example has a known result in AIRPL, not just
    # a plausible-looking spelling from the upstream catalogue.
    source = Path(__file__).resolve().parents[1] / 'repl_aplcart.def'
    entries = [json.loads('[' + line[len('APL_CART('):-1] + ']')
               for line in source.read_text(encoding='utf-8').splitlines() if line.startswith('APL_CART(')]
    for mode in ('--ref', '--force-jit'):
        for _, pattern, label, _, expr, want in entries:
            p = subprocess.run([exe, mode, '-e', '(' + expr + ')'], check=True, text=True, capture_output=True)
            assert p.stdout.strip() == want, (mode, label, p.stdout, want)
            # Replace just the upstream argument names with the same literal
            # arguments, then evaluate the *unmodified* pattern with bindings.
            names = re.findall(r'[A-Z][a-z]*', pattern)
            pieces = re.split(r'[A-Z][a-z]*', pattern)
            m = re.fullmatch('(.+?)'.join(map(re.escape, pieces)), expr)
            assert m and len(set(names)) == len(names), (label, pattern, expr)
            setup = [name + '←' + value for name, value in zip(names, m.groups())]
            check = ' ⋄ '.join(setup + ['(' + pattern + ')'])
            p = subprocess.run([exe, mode, '-e', check], check=True, text=True, capture_output=True)
            assert p.stdout.strip() == want, (mode, label, pattern, p.stdout, want)
    print("APLcart search, insert, cancel, glyph query and %d examples + named templates × 2 modes: PASS" % len(entries))
    print("AIRPL terminal keys, paste, history, resize, EOF, termios and pipe: PASS")


if __name__ == "__main__":
    main(sys.argv[1])
