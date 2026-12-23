"""AIRcc never silently substitutes native LTO for explicit LLVM bitcode."""
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile

cc, frontend = map(lambda value: Path(value).resolve(), sys.argv[1:3])
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    main, peer = root / "main.c", root / "peer.c"
    main.write_text("extern int value(void); int main(void) { return value(); }\n")
    peer.write_text("int value(void) { return 42; }\n")
    out = root / "should-not-be-created"
    env = os.environ.copy()
    # The dry run must prove routing without invoking an external Clang.
    env["AIRCC_CLANG"] = "policy-probe-clang"

    def run(tool, *args):
        return sp.run([tool, *args], cwd=root, env=env, text=True,
                      capture_output=True, timeout=30)

    def rejected(tool, message, *args):
        result = run(tool, *args)
        assert result.returncode == 1 and message in result.stderr, result
        assert not out.exists(), result

    for mode in ("-flto", "-flto=thin", "-flto=full"):
        rejected(cc, "native AIR LTO is not supported",
                 "-###", "-O2", mode, main, peer, "-o", out)
        rejected(cc, "native AIR LTO is not supported",
                 "-c", "-O2", mode, main, "-o", out)
        result = run(cc, "-###", "-emit-llvm", "-c", mode, main, "-o", out)
        assert result.returncode == 0, result
        selected = "-flto=thin" if mode == "-flto=thin" else "-flto=full"
        assert "--emit-llvm-ir" in result.stderr and selected in result.stderr, result
        assert "policy-probe-clang" in result.stderr and not out.exists(), result

    rejected(cc, "native AIR LTO is not supported",
             "--air-thin-jobs=2", "-O2", main, peer, "-o", out)
    rejected(frontend, "native AIR LTO is not supported",
             "--air-full-executable", main, "-o", out)
    rejected(frontend, "native AIR LTO is not supported",
             "--air-lto-export", main, "-o", out)
    rejected(cc, "LTO is not supported for this target",
             "--target=e2k-linux-gnu", "-emit-llvm", "-flto=thin", "-c", main, "-o", out)
    rejected(cc, "-emit-llvm requires -S",
             "-emit-llvm", "-flto=thin", main, peer, "-o", out)

    for name, flags in (("normal", ()), ("explicit-off", ("-flto", "-fno-lto"))):
        obj = root / (name + ".o")
        result = run(cc, "-O2", "-c", *flags, peer, "-o", obj)
        assert result.returncode == 0 and obj.read_bytes().startswith(b"\x7fELF"), result
    assert (root / "normal.o").read_bytes() == (root / "explicit-off.o").read_bytes()
    result = run(cc, "-O2", main, peer, "-o", root/"ordinary")
    assert result.returncode == 0, result
    assert run(root/"ordinary").returncode == 42
print("AIRCC_LTO_POLICY_PASS")
