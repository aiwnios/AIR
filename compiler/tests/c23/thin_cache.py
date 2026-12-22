"""Opt-in ThinLTO cache: exact keys, corruption checks, and atomic publication."""
from pathlib import Path
import os
import stat
import subprocess as sp
import sys
import tempfile

cli = str(Path(sys.argv[1]).resolve())
cc = sys.argv[2]
with tempfile.TemporaryDirectory(prefix="air-thin-cache-") as directory:
    work = Path(directory)
    cache = work / "cache"
    cache.mkdir(mode=0o700)
    inputs = ["main.i", "own", "imports", "identity"]
    flags = ["-O2", "-fPIE", "-mabi=sysv"]
    source = b'static int vals[10000];\nint main(void){return vals[10];}\n'
    fixture = [source, b"AIR thin own summary", b"AIR projected import summary",
               b"private toolchain+environment identity"]
    for path, data in zip(inputs, fixture):
        (work / path).write_bytes(data)

    def exe(args):
        return sp.check_output(args, cwd=work, timeout=30)

    def cmd(mode, output, opts=flags, d="cache"):
        return [cli, mode, d, *inputs, output, *opts]

    def get(output="out.o", opts=flags, d="cache"):
        return int(exe(cmd("get", output, opts, d)))

    def put(output="input.o", opts=flags, d="cache"):
        return int(exe(cmd("put", output, opts, d)))

    exe([cc, "-x", "c", "-O2", "-fPIE", "-c", "main.i", "-o", "input.o"])
    exe([cc, "-x", "c", "-O0", "-g", "-c", "main.i", "-o", "alternate.o"])
    raw = (work / "input.o").read_bytes()
    alternate = (work / "alternate.o").read_bytes()
    assert raw != alternate
    assert get() == 0
    assert put() == 0 and get() == 1
    assert (work / "out.o").read_bytes() == raw
    exe([cc, "out.o", "-o", "fixture"])
    exe(["./fixture"])
    entry, = cache.iterdir()
    assert stat.S_IMODE(entry.stat().st_mode) == 0o600
    original = entry.read_bytes()

    for i, p in enumerate(inputs):
        (work / p).write_bytes(fixture[i] + b"\x00")
        assert get() == 0, p
        assert (work / "out.o").read_bytes() == raw
        (work / p).write_bytes(fixture[i])
    for changed in ([], ["-O3", *flags[1:]], flags[::-1], [*flags, ""]):
        assert get(opts=changed) == 0
    # Position an older record under the filename for a different argv.
    # This models a hash-bucket collision without requiring a hash search.
    assert put(opts=["-O3"]) == 0
    second, = [p for p in cache.iterdir() if p != entry]
    second.write_bytes(original)
    assert get(opts=["-O3"]) == 0
    second.unlink()
    assert get() == 1

    # Corrupted/truncated trailing bytes, key bytes and complete files with
    # invalid object structure are all misses, never generated output.
    key_index = original.index(fixture[2])
    for damaged in (original[:-1], original+b"x", b"trash",
                    original[:key_index]+b"x"+original[key_index+1:],
                    original[:-1]+bytes([original[-1]^128])):
        entry.write_bytes(damaged)
        assert get() == 0
        assert (work / "out.o").read_bytes() == raw
    entry.write_bytes(original)
    for bad in (raw[:63], b"not ELF", raw[:18]+b"\x03\x00"+raw[20:],
                raw[:40]+b"\xff"*8+raw[48:], raw[:62]+b"\xff\xff"+raw[64:]):
        (work / "bad.o").write_bytes(bad)
        assert put("bad.o") == -1 and get() == 1

    # Refuse insecure directories, symlink entries and FIFOs. A cache entry
    # write uses rename, not truncation through a symlink.
    entry.unlink()
    (work / "keep").write_bytes(b"untouched")
    entry.symlink_to(work / "keep")
    assert get() == 0 and put() == 0 and get() == 1
    assert (work / "keep").read_bytes() == b"untouched"
    assert not entry.is_symlink()
    entry.unlink()
    os.mkfifo(entry, mode=0o600)
    assert get() == 0 and put() == 0 and get() == 1
    cache.chmod(0o755)
    assert put() == -1 and get() == -1
    cache.chmod(0o700)
    (work / "link").symlink_to(cache, target_is_directory=True)
    assert put(d="link") == -1 and get(d="link") == -1

    # Overlapping readers and writers for one key see complete old/new
    # objects only, never a partial file (alternate output is test-only).
    jobs = []
    for i in range(16):
        obj = "input.o" if i % 2 else "alternate.o"
        jobs.append((sp.Popen(cmd("put", obj), cwd=work, stdout=sp.PIPE), 0, None))
        dest = f"copy{i}.o"
        jobs.append((sp.Popen(cmd("get", dest), cwd=work, stdout=sp.PIPE), 1, dest))
    for process, status, dest in jobs:
        output, _ = process.communicate(timeout=30)
        assert process.returncode == 0 and int(output) == status
        if dest:
            assert (work / dest).read_bytes() in (raw, alternate)
    assert list(cache.iterdir()) == [entry]
