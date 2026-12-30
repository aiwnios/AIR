"""Check the real AIRcc O2/O3 popcount AIRRule and declined loops."""
import argparse
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess as sp
import tempfile


POSITIVES = {"s8", "s16", "s32", "s64"}
NEGATIVES = {"arbitrary", "unsigned_count", "signed_x", "volatile_x",
             "volatile_count", "atomic_count", "unsigned_narrower", "extra",
             "early_exit", "bottom", "entered", "escaped"}


def check(condition, message):
    if not condition:
        raise SystemExit(message)


def run(argv, env=None):
    result = sp.run(argv, env=env, text=True, capture_output=True, timeout=60)
    check(result.returncode == 0,
          f"{argv} failed ({result.returncode}):\n{result.stdout}{result.stderr}")
    return result.stdout


def functions_dump(text):
    return dict(re.findall(r"^function @([^\s(]+)\([^\n]*\n(.*?)^}\n?", text, re.M | re.S))


def has_native_cycle(assembly, fn):
    part = re.search(rf"^[0-9a-f]+ <{fn}>:[ \t]*\n(.*?)(?:\n[ \t]*\n|\Z)",
                     assembly, re.M | re.S)
    check(part is not None, f"missing {fn} in disassembly")
    entries = re.findall(r"^[ \t]*([0-9a-f]+):[ \t]+(?:[0-9a-f]{2}[ \t]+)+"
                         r"([a-z][a-z0-9]*)[ \t]*(.*)$", part[1], re.M)
    check(entries, f"missing native instructions in {fn}")
    addresses = [int(a, 16) for a, _, _ in entries]
    known = set(addresses)
    edges = {}
    for k, (address, (_, mnemonic, operand)) in enumerate(zip(addresses, entries)):
        after = [addresses[k+1]] if k+1 < len(addresses) else []
        if mnemonic.startswith(("ret", "hlt", "ud2")):
            after = []
        if mnemonic.startswith("j"):
            target = re.match(r"([0-9a-f]+)\b", operand)
            check(target is not None, f"unexpected indirect native edge in {fn}: {operand}")
            dest = int(target[1], 16)
            check(dest in known, f"unexpected native jump out of {fn}: {operand}")
            after = [dest] if mnemonic.startswith("jmp") else [dest, *after]
        edges[address] = after

    active, visited = set(), set()

    def cycle(address):
        if address in active:
            return True
        if address in visited:
            return False
        active.add(address)
        hit = any(cycle(x) for x in edges[address])
        active.remove(address)
        visited.add(address)
        return hit

    return cycle(addresses[0])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aircc", type=Path, required=True)
    parser.add_argument("--cc", required=True)
    parser.add_argument("--control-fe", type=Path, help="optional matched no-commit AIRRules adapter")
    args = parser.parse_args()
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "amd64"):
        raise SystemExit(77)
    objdump = shutil.which("objdump")
    check(objdump, "x64 popcount regression needs objdump")
    here = Path(__file__).resolve().parent
    source = here / "loops.c"
    base = [args.aircc.resolve(), "-std=c23"]
    expected = POSITIVES | NEGATIVES
    plain = functions_dump(run([*base, "-O1", "--emit-cir", source, "-o", "-"]))
    check(plain.keys() == expected, f"unexpected C23 fixture: {list(plain)}")
    check(all(" popcount\n" not in body for body in plain.values()), "O1 used the production rule")
    for mode in ("-O2", "-O3"):
        cir = [*base, mode, "--emit-cir", source, "-o", "-"]
        matched = functions_dump(run(cir))
        check(matched.keys() == expected, f"{mode}: unexpectedly changed function inventory")
        for fn, body in matched.items():
            n = body.count(" popcount\n")
            check(n == (fn in POSITIVES), f"{mode}: {fn} selected {n} times")
            if fn in POSITIVES:
                check(body.count("  branch ") == 1, f"{mode}: {fn} lost its original zero guard")
        oracle = "popcount loop: 262156 positive width/input checks; 14 negative runtime checks\n"
        with tempfile.TemporaryDirectory() as out:
            obj, exe = Path(out, "loops.o"), Path(out, "oracle")
            cc = [*base, mode, "-c", source, "-o", obj]
            link = [args.cc, "-std=c11", "-O2", here / "oracle.c", obj, "-o", exe]
            run(cc)
            dis = run([objdump, "-d", obj])
            for fn in POSITIVES:
                check(not has_native_cycle(dis, fn), f"{mode}: {fn} still has a native CFG cycle")
            check(not re.search(r"\bpopcnt\w*\s", dis), f"{mode}: default x64 assumes POPCNT")
            run(link)
            check(run([exe]) == oracle, f"{mode}: bad native oracle marker")
            if args.control_fe:
                env = dict(os.environ, AIRC23_FE=str(args.control_fe.resolve()))
                control = functions_dump(run(cir, env))
                check(control.keys() == expected and
                      all(" popcount\n" not in body for body in control.values()),
                      f"{mode}: mutation control still generated popcount")
                check(all(control[fn] == matched[fn] for fn in NEGATIVES),
                      f"{mode}: rule changed a declined function")
                run(cc, env)
                dis = run([objdump, "-d", obj])
                check(all(has_native_cycle(dis, fn) for fn in POSITIVES),
                      f"{mode}: mutation control did not retain the old native loop")
                run(link)
                check(run([exe]) == oracle, f"{mode}: bad disabled-rule oracle marker")
            # The public driver does not forward -g to its --emit-cir lane.
            # Verify the real debug object path instead.
            run([*cc, "-g"])
            dis = run([objdump, "-d", obj])
            check(all(has_native_cycle(dis, fn) for fn in POSITIVES),
                  f"{mode}: the native debug lane did not retain the old loop")
            if mode == "-O3":
                # Native O3 can branch directly on a C int comparison, while
                # --emit-cir retains the bool cast. Exercise both real native
                # forms explicitly (s16 uses the reversed `0 != x` guard).
                for flag in ("--air-logical-value-chains", "--no-air-logical-value-chains"):
                    run([*cc, flag])
                    dis = run([objdump, "-d", obj])
                    check(all(not has_native_cycle(dis, fn) for fn in POSITIVES),
                          f"{mode} {flag}: positive loop not collapsed")
                    check(all(has_native_cycle(dis, fn) for fn in NEGATIVES),
                          f"{mode} {flag}: declined loop changed")
                    check(not re.search(r"\bpopcnt\w*\s", dis),
                          f"{mode} {flag}: default x64 assumes POPCNT")
                    run(link)
                    check(run([exe]) == oracle, f"{mode} {flag}: bad native oracle marker")
                    run([*cc, flag, "-g"])
                    dis = run([objdump, "-d", obj])
                    check(all(has_native_cycle(dis, fn) for fn in expected),
                          f"{mode} {flag}: debug lane did not retain the old loops")
        print(mode, oracle.strip())


if __name__ == "__main__":
    main()
