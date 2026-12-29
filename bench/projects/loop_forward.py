"""Pinned zlib puff.c, randomized baseline/A/A/candidate, GCC checksum oracle."""
import argparse
import csv
import os
from pathlib import Path
import random
import subprocess as sp
import sys
import tempfile
import zlib

from run import CASES, positive, sha256, source_pin


def run(*cmd, **kwargs):
    return sp.run(cmd, check=True, stdout=sp.PIPE, **kwargs).stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("baseline", "aircc", "source-root"):
        parser.add_argument("--" + key, type=Path, required=True)
    parser.add_argument("--cpu", type=int, required=True)
    parser.add_argument("--rounds", type=positive, default=13)
    args = parser.parse_args()
    os.sched_setaffinity(0, {args.cpu})
    project = args.source_root / "zlib"
    src = project / "contrib/puff/puff.c"
    print(source_pin(project, "zlib"), sha256(src), file=sys.stderr)
    env = {k: v for k, v in os.environ.items() if not k.startswith("AIR_")}
    env["AIR_LOOP_FORWARD_TRACE"] = "1"
    rng = random.Random(258)
    modes = {"A": args.baseline, "AA": args.baseline, "B": args.aircc}
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(["case", "pair", "mode", "seconds", "checksum"])
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp)
        for mode, cc in [*modes.items(), ("gcc", "gcc")]:
            obj = root / (mode + ".o")
            # At higher optimization GCC may specialize the static function's ABI.
            tier = "-O0" if mode == "gcc" else "-O3-aggressive"
            run(cc, tier, "-fno-asynchronous-unwind-tables", "-c", src, "-o", obj, env=env)
            print(mode, sha256(obj), file=sys.stderr)
            run("objcopy", "--globalize-symbol=construct", obj)
            run("gcc", "-O2", CASES / "loop_forward.c", obj, "-o", root / mode)
        if (root / "A.o").read_bytes() != (root / "AA.o").read_bytes():
            raise ValueError("A/A objects differ")
        for case in ("19", "288", "short", "decode"):
            gen = random.Random(258)
            size = 48 if case == "short" else 4096
            raw = bytes(gen.randrange(16) for _ in range(size))
            compressor = zlib.compressobj(9, wbits=-15)
            data = compressor.compress(raw) + compressor.flush()
            if (data[0] >> 1) & 3 != 2:
                raise ValueError("dynamic Huffman block required")

            def measure(mode):
                seconds, check = run(root / mode, case, input=data).decode().split()
                return float(seconds), check

            _, oracle = measure("gcc")
            for pair in range(-1, args.rounds):
                for mode in rng.sample(list(modes), 3):
                    seconds, check = measure(mode)
                    if check != oracle:
                        raise ValueError(f"{case} {mode} returned {check}, GCC returned {oracle}")
                    if pair >= 0:
                        writer.writerow([case, pair, mode, seconds, check])
            sys.stdout.flush()


if __name__ == "__main__":
    main()
