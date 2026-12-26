"""Integration tests for the shipped interactive editor. No terminal emulator required."""
import errno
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
    print("AIRPL terminal keys, paste, history, resize, EOF, termios and pipe: PASS")


if __name__ == "__main__":
    main(sys.argv[1])
