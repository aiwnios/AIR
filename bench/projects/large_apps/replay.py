"""Replay +/- records from pcre2grep and rank the surviving rows by churn."""
import sys


def replay(lines, files, rows):
    live = {}
    changes = {}
    for line in lines:
        op, row, file, value = line.split()
        key = (int(file), int(row))
        if not (0 <= key[0] < files and 0 <= key[1] < rows):
            raise ValueError(f"out of bounds: {key}")
        if op == b"-":
            if live.pop(key, None) != value:
                raise ValueError(f"stale removal: {key}")
        elif op == b"+" and key not in live:
            live[key] = value
            changes[key] = changes.get(key, 0) + 1
        else:
            raise ValueError(f"unexpected record: {line!r}")
    if len(live) != files * rows:
        raise ValueError("incomplete final snapshot")
    for key in sorted(live, key=lambda k: (-changes[k], k)):
        yield b"%03d:%03d %s %d\n" % (*key, live[key], changes[key])


if __name__ == "__main__":
    files, rows = map(int, sys.argv[1:])
    sys.stdout.buffer.writelines(replay(sys.stdin.buffer, files, rows))
