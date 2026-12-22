"""The generated rule rewrites exactly its checked source-native shape."""
import argparse
from pathlib import Path
import re
import subprocess as sp
import tempfile


def must(ok, why):
    if not ok:
        raise RuntimeError(why)


def run(argv):
    proc = sp.run(argv, text=True, capture_output=True, timeout=60)
    must(proc.returncode == 0, (argv, proc.returncode, proc.stderr, proc.stdout))
    return proc.stdout


def functions(dump):
    return dict(re.findall(r"^function @([^\s(]+)\([^\n]*\n(.*?)^}\n?", dump, re.M | re.S))


def branches(body):
    return len(re.findall(r"^  branch ", body, re.M))


def main():
    cli = argparse.ArgumentParser()
    cli.add_argument("--aircc", type=Path, required=True)
    cli.add_argument("--frontend", type=Path, required=True)
    cli.add_argument("--cc", required=True)
    cfg = cli.parse_args()
    here = Path(__file__).resolve().parent
    src = here/"cases.c"
    cmd = [cfg.frontend, "--emit-cir", src, "-o", "-"]
    off = functions(run(cmd + ["-O0"]))
    on = functions(run(cmd + ["-O2"]))
    debug = functions(run(cmd + ["-O2", "-g"]))
    must(len(on) == 16 and on.keys() == off.keys() == debug.keys(), (off.keys(),on.keys()))
    for name in ("direct", "with_alias", "with_float", "inverted", "inverse_alias", "inverse_float"):
        must(branches(off[name]) == 1 and branches(debug[name]) == 1 and branches(on[name]) == 0,
             (name, off[name], on[name]))
    # Preserve the independent false entry while avoiding the second branch.
    for name, value in (("shared_false", 0), ("inverse_shared_false", 1)):
        ref = on[name]
        must(branches(off[name]) == 2 and branches(ref) == 1 and
             re.search(rf"%([0-9]+) = const i32 0x{value}\n  return %\1\b", ref),
             (name,off[name],ref))
    for name in ("observed_arm", "raw_integer", "wide_return", "inverse_raw",
                 "inverse_observed_arm", "label_entry", "targetable_asm", "not_return_arms"):
        must(branches(on[name]) != 0, (name,on[name]))

    with tempfile.TemporaryDirectory() as path:
        root = Path(path)
        for tag, compiler, extra in (("native",cfg.aircc,["-std=c23"]),
                                      ("host",cfg.cc,[])):
            obj, app = root/f"{tag}.o", root/tag
            run([compiler, "-O2", *extra, "-c", src, "-o", obj])
            run([cfg.cc, "-O2", here/"oracle.c", obj, "-o", app])
            must(run([app]).startswith("terminal return oracle:"), tag)


if __name__ == "__main__":
    main()
