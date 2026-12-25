"""End-to-end gate for the opt-in AIR counted-loop memory idioms.

Every program is also linked against an independent host build. The AIR
assembly of each function is compared with and without the flag: admitted
loops must change, and every named control must stay byte-identical.
"""
import argparse
from pathlib import Path
import re
import subprocess as sp
import tempfile

ON = "--air-loop-idioms"
OFF = "--no-air-loop-idioms"
# This gate isolates loop idioms; the counted-loop vectorizer and the
# source unroller have their own suites. Keep the loop available to AIR
# rather than testing an already expanded straight-line sequence.
ISOLATE = ["--no-air-loop-vectorize", "-fno-unroll-loops"]
POSITIVE = {"fill8", "fill17", "fill32", "fill64", "fill128",
            "local_copy", "local_word_copy", "eq8", "eq64", "eqw",
            "dw_fill", "ptr_fill", "dw_local_copy", "rfill", "rlocal_copy",
            "ufill2", "ufill2_odd", "ulocal_copy", "find2", "findb", "slen",
            "diffzero", "diffnonzero"}
CONTROL = {"overlap", "fill_dynamic", "fill_volatile", "fill_wide", "fill129",
           "live_index", "ne8", "eqv", "ptr_copy", "rcopy_args",
           "ucopy2_args", "ufill2_gap", "find_bad", "slen_bad", "diffraw"}


def check(ok, message):
    if not ok:
        raise SystemExit(message)


def run(argv, expect=0):
    result = sp.run(argv, text=True, capture_output=True, timeout=120)
    if expect == 0:
        check(result.returncode == 0,
              f"{argv} failed ({result.returncode}):\n{result.stdout}{result.stderr}")
    else:
        check(result.returncode != 0 and expect in result.stderr,
              f"{argv} unexpectedly accepted or changed diagnostic:\n{result.stderr}")
    return result


def function_bytes(asm):
    """Map each emitted function to its encoded bytes."""
    out = {}
    for name, body in re.findall(r'^"([^"]+)":\n(.*?)^\t\.size', asm, re.M | re.S):
        out[name] = bytes.fromhex("".join(re.findall(r"0x([0-9a-f]{2})", body)))
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aircc", required=True, type=Path)
    parser.add_argument("--cc", required=True)
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    source = here / "idioms.c"
    oracle = here / "oracle.c"
    aircc = args.aircc.resolve()
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        outputs = {}
        for mode, compiler, extra in (("host", args.cc, []),
                                     ("stock", aircc, [OFF, *ISOLATE]),
                                     ("rule", aircc, ISOLATE)):
            exe = work / mode
            run([compiler, "-O2", *extra, source, oracle, "-o", exe])
            outputs[mode] = run([exe]).stdout
        check(outputs["stock"] == outputs["host"], "stock AIRcc differs from the host oracle")
        check(outputs["rule"] == outputs["host"], "loop-idiom AIRcc differs from the host oracle")

        # Isolate the loop idioms: the unrelated unreachable-block cleanup
        # also shrinks the stock code and would mask the idiom's size delta.
        CLEAN = "--no-air-cfg-cleanup"
        stock_asm = run([aircc, "-O2", OFF, *ISOLATE, CLEAN, "-S", source, "-o", "-"]).stdout
        rule_asm = run([aircc, "-O2", *ISOLATE, CLEAN, "-S", source, "-o", "-"]).stdout
        explicit = run([aircc, "-O2", ON, *ISOLATE, CLEAN, "-S", source, "-o", "-"]).stdout
        disabled = run([aircc, "-O2", ON, OFF, *ISOLATE, CLEAN, "-S", source, "-o", "-"]).stdout
        check(explicit == rule_asm, "the default is not the explicit opt-in")
        check(run([aircc, "-O0", "-c", source, "-o", str(work / "zero.o")]).returncode == 0,
              "the implicit default must quietly disable at -O0")
        stock, rule = function_bytes(stock_asm), function_bytes(rule_asm)
        check(stock.keys() == rule.keys() == POSITIVE | CONTROL,
              f"unexpected fixture inventory: {sorted(stock)}")
        for fn in sorted(POSITIVE):
            check(stock[fn] != rule[fn], f"{fn} was admitted but its code did not change")
        for fn in sorted(CONTROL):
            check(stock[fn] == rule[fn],
                  f"control {fn} changed ({len(stock[fn])} -> {len(rule[fn])} bytes)")
        check(disabled == stock_asm, "the last-wins disable did not restore stock code")

        run([aircc, "-O0", ON, "-c", source, "-o", work / "denied.o"],
            expect="requires native source AIR without debug or LTO")
        print(f"loop idioms: {len(POSITIVE)} admitted C loops rewritten, "
              f"{len(CONTROL)} controls unchanged, host/stock/rule outputs identical")


if __name__ == "__main__":
    main()
