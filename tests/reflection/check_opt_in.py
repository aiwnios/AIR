#!/usr/bin/env python3
"""Check optional registry emission independently of DWARF and object bytes."""
import argparse
import json
from pathlib import Path
import struct
import subprocess as sp
import tempfile


def run(*args, ok=True, message=None):
    p = sp.run(args, text=True, capture_output=True, timeout=30)
    assert (p.returncode == 0) == ok, (args, p.returncode, p.stderr)
    assert message is None or message in p.stderr, (args, p.stderr)
    return p.stdout


def check(args, w):
    src, obj = w / "one.c", w / "one.o"
    side = w / "one.reflect"
    src.write_text(
        "struct T { struct T *next; int value; };\n"
        "static int read_value(struct T *p) { return p->value; }\n"
        "int main(void) { int marker=7; struct T local = {0, marker}; return read_value(&local) != marker; }\n"
    )
    cc = [args.aircc, "-O0", "-g", "-c"]
    run(*cc, src, "-o", obj)
    original = obj.read_bytes()
    assert not side.exists()
    assert b".air.reflect\0" not in original

    flag = f"-freflection={side}"
    if args.mode == "OFF":
        run(*cc, flag, src, "-o", obj, ok=False, message="AIR_ENABLE_REFLECTION=ON")
        assert not side.exists()
        assert obj.read_bytes() == original
    else:
        run(*cc, flag, src, "-o", obj)
        assert obj.read_bytes() != original
        assert b".air.reflect\0" in obj.read_bytes()
        contents = side.read_bytes()
        magic, version, ntypes, nmembers, _, nfuncs, nparams, strings = struct.unpack_from("<8I", contents)
        assert (magic, version) == (0x46525241, 2)
        assert ntypes >= 2 and nmembers >= 2 and nfuncs >= 2 and nparams >= 1 and strings
        # A previous sidecar is never truncated, and incompatible modes
        # or failures may not leave a new one behind.
        run(*cc, flag, src, "-o", obj, ok=False, message="must be a new file")
        assert side.read_bytes() == contents
        novel = w / "failed.reflect"
        fail_flag = f"-freflection={novel}"
        run(args.aircc, "-E", fail_flag, src, ok=False, message="requires one native")
        broken = w / "broken.c"
        broken.write_text("invalid declaration\n")
        run(*cc, fail_flag, broken, "-o", w / "broken.o", ok=False)
        assert not novel.exists()
        # The assembler returning failure also must not expose the private
        # frontend sidecar. GNU as treats the error directive as a failure.
        asm_failure = w / "asm_failure.c"
        asm_failure.write_text('__asm__(".error \\"intentional test failure\\"");\nint x;\n')
        run(*cc, "-fno-integrated-as", fail_flag, asm_failure, "-o", w / "asm_failure.o", ok=False)
        assert not novel.exists()

    if args.airdb:
        exe = w / "one"
        run(args.aircc, obj, "-o", exe)
        run(exe)
        dbg = json.loads(run(args.airdb, "elf", exe, "function", "main"))
        assert dbg["mapped_lines"] > 0, dbg
        # The native C23 producer currently supplies line tables, not all
        # local-variable debug info. Test the debugger's existing DWARF
        # locals with an independent, ordinary DWARF4 producer.
        host = w / "one-with-dwarf"
        run(args.cc, "-gdwarf-4", "-O0", "-fno-omit-frame-pointer", src, "-o", host)
        host_dbg = json.loads(run(args.airdb, "elf", host, "function", "main"))
        assert any(v["name"] == "marker" for v in host_dbg["declarations"]), host_dbg
        state = json.loads(run(args.airdb, "elf", exe, "stats"))
        if args.mode == "ON":
            # The opt-in producer embeds .air.reflect in the object itself, so
            # airdb must read the registry from a real compiled object.
            obj_state = json.loads(run(args.airdb, "elf", obj, "stats"))
            assert obj_state["reflect_types"] == ntypes, obj_state
            assert obj_state["reflect_funcs"] == nfuncs, obj_state
            assert state["reflect_types"] == ntypes and state["reflect_funcs"] == nfuncs, state
        else:
            assert state["reflect_types"] == state["reflect_funcs"] == 0, state


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--aircc", required=True)
    p.add_argument("--mode", choices=("ON", "OFF"), required=True)
    p.add_argument("--airdb")
    p.add_argument("--cc", default="cc")
    args = p.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-reflection-opt-in-") as work:
        check(args, Path(work))
