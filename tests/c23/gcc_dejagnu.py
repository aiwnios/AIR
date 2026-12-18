#!/usr/bin/env python3
"""Run the unmodified pinned GCC dg.exp through genuine GNU DejaGnu."""

import argparse
import collections
import json
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import subprocess as sp
import sys

sys.path.insert(0, str(Path(__file__).with_name("realbuild")))
import clean_project_gate as audit

PIN = "5115c7e447fc07457443df874bf57840e8316d5f"
SMOKE = ("c23-align-1.c", "c23-align-10.c", "c23-auto-1.c", "c23-nullptr-2.c")
# These pinned cases exercise stdbool values or constexpr record copies
# and internal linkage (2a uses 2b as an additional source). They only
# compute values and call abort/exit. The wrapper requires isolation.
VETTED_RUN = ("c23-bool-1.c", "c23-bool-2.c", "c23-constexpr-2a.c")
# Profiles select paths with DejaGnu's own runtest_file_p suffix matcher.
# gcc.dg/torture also searches c-c++-common/torture; a qualified selector
# prevents the two copies of a shared basename from running together.
PROFILES = {
    "standards-compile": ("gcc.dg", "dg.exp", "compile", True, ("c23-", "c2x-", "gnu23-", "gnu2x-", "bitint-")),
    "standards-execute": ("gcc.dg", "dg.exp", "run", False, ("c23-", "c2x-", "gnu23-", "gnu2x-", "bitint-")),
    "dg-torture-compile": ("gcc.dg/torture", "dg-torture.exp", "compile", True, ()),
    "dg-torture-execute": ("gcc.dg/torture", "dg-torture.exp", "run", False, ()),
    "c-torture-compile": ("gcc.c-torture/compile", "compile.exp", "compile", True, ()),
    "c-torture-execute": ("gcc.c-torture/execute", "execute.exp", "run", True, ()),
}
MODES = re.compile(rb"\{\s*dg-do\s+([a-z-]+)")
STATES = re.compile(
    r"^(PASS|FAIL|XFAIL|XPASS|UNSUPPORTED|UNRESOLVED|ERROR|UNTESTED):\s+(.*)$", re.M
)


def executable(name):
    p = shutil.which(name)
    if not p:
        raise RuntimeError(f"missing executable {name}")
    return Path(p).resolve(strict=True)


def native_resources(cc, override):
    """Match the build-tree AIR driver's private headers, or an explicit install path."""
    root = (override or cc.parent / "air-c23-include").resolve()
    reference = Path(__file__).resolve().parents[2] / "tools/c23/frontend/include"
    expected = sorted(p.relative_to(reference) for p in reference.rglob("*.h"))
    if not expected:
        raise RuntimeError(f"cannot identify AIR private header inventory in {reference}")
    missing = [str(name) for name in expected if not (root / name).is_file()]
    if missing:
        raise RuntimeError(
            f"incomplete native AIR header package at {root}: missing {', '.join(missing)}; "
            "copy air-c23-include alongside aircc or pass --include-dir"
        )
    return root, {str(name): audit.digest(root / name) for name in expected}


def checked_pin(repo):
    def git(*args):
        return sp.check_output(["git", "-C", repo, *args], text=True)

    rev = git("rev-parse", "HEAD").strip()
    if rev != PIN:
        raise RuntimeError(f"GCC source pin mismatch: {rev}, expected {PIN}")
    if git("status", "--porcelain", "--untracked-files=all", "--", "gcc/testsuite"):
        raise RuntimeError("GCC testsuite must be clean (including no untracked files)")
    root = repo / "gcc/testsuite"
    required = ("gcc.dg/dg.exp", "lib/gcc.exp", "lib/gcc-dg.exp", "config/default.exp")
    if not all((root / p).is_file() for p in required):
        raise RuntimeError(
            "missing real GCC Tcl test drivers; use the full pinned GCC checkout"
        )
    inventory = git("ls-files", "-t", "--", "gcc/testsuite").splitlines()
    if any(entry.startswith("S ") for entry in inventory) or git(
        "ls-files", "--deleted", "--", "gcc/testsuite"
    ):
        raise RuntimeError("pinned GCC testsuite paths are not fully materialized")
    unique = inventory
    if len(unique) < 100000:
        raise RuntimeError(
            f"incomplete GCC checkout: only {len(unique)} testsuite paths"
        )
    return root, len(unique)


def profile_selection(suite, mode, requested, shard):
    relative, harness, action, implicit, prefixes = PROFILES[mode]
    root = suite / relative
    if not (root / harness).is_file():
        raise RuntimeError(f"missing pinned upstream driver: {relative}/{harness}")
    candidates = sorted(p.name for p in root.glob("*.c") if not prefixes or p.name.startswith(prefixes))
    if requested:
        candidates = sorted(requested)
    if len(candidates) != len(set(candidates)):
        raise RuntimeError("provide unique exact C case basenames")
    eligible, excluded = [], []
    for name in candidates:
        if (not re.fullmatch(r"[A-Za-z0-9._+-]+\.c", name) or not (root / name).is_file()
            or (prefixes and not name.startswith(prefixes))):
            raise RuntimeError(f"not an exact {relative} C case: {name}")
        modes = set(MODES.findall((root / name).read_bytes()))
        allowed = {b"run"} if action == "run" else {b"preprocess", b"compile", b"assemble", b"link"}
        if (not modes and implicit) or (modes and modes <= allowed):
            eligible.append(name)
        elif requested:
            raise RuntimeError(f"case has a missing or incompatible {action} action: {name}")
        else:
            excluded.append(name)
    index, count = shard
    cases = eligible[index-1::count]
    if not cases:
        raise RuntimeError("no eligible cases in requested shard")
    details = {
        "profile_driver": f"{relative}/{harness}",
        "profile_action": action,
        "profile_shard": [index, count],
        "profile_total_eligible": len(eligible),
        "profile_eligible_by_prefix": {
            prefix: sum(name.startswith(prefix) for name in eligible)
            for prefix in prefixes
        },
    }
    return cases, excluded, relative, harness, details


def select(suite, mode, requested):
    path = suite / "gcc.dg"
    if mode == "smoke":
        names = list(SMOKE)
    elif mode == "c23-compile":
        names = sorted(
            p.name
            for p in path.glob("*.c")
            if p.name.startswith(("c23-", "gnu23-", "bitint-"))
        )
    elif mode == "vetted-run":
        names = list(VETTED_RUN)
    else:
        names = requested
    if not names or len(set(names)) != len(names):
        raise RuntimeError("provide nonempty unique exact gcc.dg basenames")
    cases = []
    excluded = []
    for name in names:
        if (
            not re.fullmatch(r"[A-Za-z0-9._+-]+\.c", name)
            or not (path / name).is_file()
        ):
            raise RuntimeError(f"not an existing exact gcc.dg C case: {name}")
        if (suite / "c-c++-common" / name).exists():
            raise RuntimeError(
                f"ambiguous dg.exp basename in C/C++ common tests: {name}"
            )
        modes = set(MODES.findall((path / name).read_bytes()))
        if mode == "vetted-run":
            if modes != {b"run"}:
                raise RuntimeError(
                    f"unexpected action in vetted runtime fixture {name}"
                )
        elif not modes or not modes <= {b"preprocess", b"compile", b"assemble"}:
            if mode != "c23-compile":
                raise RuntimeError(
                    f"case has no explicit safe compile-only action: {name}"
                )
            excluded.append(name)
            continue
        cases.append(name)
    if not cases:
        raise RuntimeError("no matching eligible test cases")
    return cases, excluded


def tcl_path(path):
    # DejaGnu's Unix spawn layer interprets compiler as a shell command.
    if not re.fullmatch(r"[/a-zA-Z0-9._+\-]+", str(path)):
        raise RuntimeError(f"use paths without Tcl/Unix spawn metacharacters: {path}")
    return "{" + str(path) + "}"


def env_for(out, extra_lib):
    env = os.environ.copy()
    for key in list(env):
        if key.startswith(("AIRC23_", "AIRCC_", "LC_")) or key in {
            "DEJAGNU",
            "EXPECT",
            "TCLLIBPATH",
            "TCL_LIBRARY",
            "LD_PRELOAD",
            "LD_LIBRARY_PATH",
            "GCC_EXEC_PREFIX",
            "COMPILER_PATH",
            "CPATH",
            "LIBRARY_PATH",
            "CFLAGS",
            "TEST_ALWAYS_FLAGS",
            "GCC_UNDER_TEST",
            "TOOL_EXECUTABLE",
            "GCOV",
            "CC",
            "CXX",
        }:
            env.pop(key)
    home = out / "home"
    home.mkdir()
    tmp = out / "tmp"
    tmp.mkdir()
    site = out / "global-site.exp"
    site.touch()
    env.update(HOME=str(home), TMPDIR=str(tmp), DEJAGNU=str(site), LC_ALL="C", TZ="UTC")
    if extra_lib:
        env["LD_LIBRARY_PATH"] = str(extra_lib)
    return env


def sandbox(command, out, readonly):
    bwrap = executable("bwrap")
    # Expose only distro tools/runtime, pinned inputs, and this one writable
    # scratch output. No ordinary home, checkout, or network in the guest.
    args = [
        bwrap,
        "--die-with-parent",
        "--unshare-all",
        "--cap-drop",
        "ALL",
        "--ro-bind",
        "/usr",
        "/usr",
        "--symlink",
        "usr/bin",
        "/bin",
        "--symlink",
        "usr/lib",
        "/lib",
        "--symlink",
        "usr/lib",
        "/lib64",
        "--dev",
        "/dev",
        "--proc",
        "/proc",
        "--tmpfs",
        "/tmp",
    ]
    for item in sorted({p for p in readonly if not p.is_relative_to("/usr")}, key=str):
        args += ["--ro-bind", item, item]
    return [*args, "--bind", out, out, "--chdir", out, "--", *command]


def run(a):
    if platform.system() != "Linux" or platform.machine() != "x86_64":
        raise RuntimeError("native Unix board currently requires Linux x86-64")
    out = a.out.resolve()
    tcl_path(out)
    out.mkdir(parents=True, exist_ok=False)
    report = {
        "status": "infrastructure-error",
        "gcc_revision": PIN,
        "mode": a.mode,
        "arm": "gcc-control" if a.baseline else "native-air",
    }
    try:
        suite, total = checked_pin(a.gcc_source.resolve(strict=True))
        tcl_path(suite)
        relative, harness = "gcc.dg", "dg.exp"
        if a.mode in PROFILES:
            names, excluded, relative, harness, details = profile_selection(
                suite, a.mode, a.case, a.shard
            )
            report.update(details)
        else:
            names, excluded = select(suite, a.mode, a.case)
        runtest = executable(a.runtest)
        lib = (
            a.expect_library_dir.resolve(strict=True) if a.expect_library_dir else None
        )
        env = env_for(out, lib)
        try:
            version = sp.check_output(
                [runtest, "--version"], env=env, text=True, stderr=sp.STDOUT, timeout=10
            ).strip()
        except sp.CalledProcessError as e:
            raise RuntimeError(
                "runtest/Expect cannot start: " + e.output.strip()
            ) from e
        if not all(
            v in version for v in ("DejaGnu version", "Expect version", "Tcl version")
        ):
            raise RuntimeError(
                "runtest --version did not identify GNU DejaGnu, Expect and Tcl"
            )
        gcc = executable(a.hostcc)
        cc = gcc if a.baseline else executable(a.cc)
        native_frontend = cc.with_name("airc23-fe")
        if not a.baseline and (
            cc.name != "aircc" or cc.samefile(gcc) or not native_frontend.is_file()
        ):
            raise RuntimeError(
                "candidate must be a native aircc with a sibling airc23-fe, not GCC"
            )
        if not a.baseline:
            with cc.open("rb") as f:
                if f.read(4) != b"\x7fELF":
                    raise RuntimeError("candidate aircc must be the native ELF driver")
        inc = None
        if not a.baseline:
            inc, hashes = native_resources(cc, a.include_dir)
            report.update(native_include_dir=str(inc), native_header_sha256=hashes)
        elif a.include_dir:
            inc = a.include_dir.resolve(strict=True)
        if inc:
            env["AIRC23_INCLUDE"] = str(inc)
        env["AIRCC_LINKER"] = str(
            gcc
        )  # real object-only link driver, separately traced
        forbidden_path = out / "trap-bin"
        forbidden_path.mkdir()
        # GCC_UNDER_TEST and AIRCC_LINKER are absolute. Trap accidental
        # implicit compiler resolution by the enclosing Tcl framework.
        for name in (
            "gcc",
            "cc",
            "clang",
            "clang++",
            "cpp",
            "chibicc",
            "tcc",
            "llvm2air.py",
            "airc",
        ):
            trap = forbidden_path / name
            trap.write_text(
                "#!/bin/sh\nprintf '%s\\n' \"$0 $*\" >> "
                + shlex.quote(str(out / "unexpected-compiler.log"))
                + "\nexit 126\n"
            )
            trap.chmod(0o755)
        if not a.baseline:
            env["PATH"] = str(forbidden_path) + os.pathsep + env.get("PATH", os.defpath)
        (out / "invocations").mkdir()
        (out / "traces").mkdir()
        wrapper = audit.mk_wrapper(out, cc, "target", [], not a.baseline)
        triplet = "x86_64-pc-linux-gnu"
        (out / "site.exp").write_text(
            "# Only local DejaGnu configuration; upstream files untouched.\n"
            + "\n".join(
                f"set {name}_triplet {triplet}" for name in ("build", "host", "target")
            )
            + f"\nset GCC_UNDER_TEST {tcl_path(wrapper)}\nset tmpdir {tcl_path(out/'tmp')}\nset tool gcc\n"
        )
        command = [
            runtest,
            "--tool",
            "gcc",
            "--srcdir",
            suite,
            "--target_board",
            "unix",
            harness + "=" + " ".join(
                [f"{relative}/{name}" for name in names] if a.mode in PROFILES else names
            ),
        ]
        if a.mode == "vetted-run" or a.mode in PROFILES:
            readonly = [suite, runtest.parent.parent, cc.parent]
            if inc:
                readonly.append(inc)
            if lib:
                readonly.append(lib)
            command = sandbox(command, out, readonly)
        report.update(
            tool_versions=version,
            source_paths_tracked=total,
            srcdir=str(suite),
            selected_files=names,
            excluded_files=excluded,
            compiler=str(cc),
            compiler_sha256=audit.digest(cc),
            frontend_sha256=audit.digest(native_frontend) if not a.baseline else None,
            command=list(map(str, command)),
        )
        with (out / "runtest.stdout").open("wb") as log:
            child = sp.run(
                command,
                cwd=out,
                env=env,
                stdout=log,
                stderr=sp.STDOUT,
                timeout=a.timeout,
            )
        report["runtest_returncode"] = child.returncode
        summary = (out / "gcc.sum").read_text(errors="replace")
        rawlog = (out / "gcc.log").read_text(errors="replace")
        if (
            "=== gcc Summary ===" not in summary
            or str(suite / relative / harness) not in rawlog
        ):
            raise RuntimeError(
                "missing genuine pinned GCC driver results; see runtest.stdout/gcc.log"
            )
        found = STATES.findall(summary)
        counts = collections.Counter(kind for kind, _ in found)
        targets = {f"{relative}/{name}": name for name in names}
        primary_states = collections.defaultdict(set)
        for kind, test in found:
            word = test.split(maxsplit=1)[0] if test.strip() else ""
            if word in targets:
                primary_states[targets[word]].add(kind)
        named_results = set(primary_states)
        no_applicable = len(named_results) == len(names) and all(
            states <= {"UNSUPPORTED", "UNTESTED"} for states in primary_states.values()
        )
        rs = audit.records(out)
        attempts = {
            Path(arg).name
            for r in rs
            for arg in r.get("argv", [])
            if Path(arg).name in names
        }
        frontend = {
            Path(arg).name
            for r in rs
            if r.get("native_frontends")
            for arg in r.get("argv", [])
            if Path(arg).name in names
        }
        report.update(
            dg_assertions=dict(counts),
            files_with_dg_results=sorted(named_results),
            selected_without_results=sorted(set(names)-named_results),
            files_with_compiler_invocation=sorted(attempts),
            files_with_native_frontend=sorted(frontend),
            wrapper_invocations=len(rs),
            forbidden_invocations=sum(bool(r.get("forbidden_children")) for r in rs),
        )
        if not named_results or (not attempts and not no_applicable):
            raise RuntimeError("no selected upstream test reached GCC_UNDER_TEST")
        if not a.baseline:
            if not frontend and not no_applicable:
                raise RuntimeError("no selected test reached the original AIR frontend")
            expected_driver = {str(cc): report["compiler_sha256"]}
            expected_frontend = {str(native_frontend): report["frontend_sha256"]}
            mixed = [
                r
                for r in rs
                if r.get("air_driver_programs") != expected_driver
                or (
                    r.get("native_frontends")
                    and r["native_frontends"] != expected_frontend
                )
            ]
            report["wrong_native_tool_invocations"] = len(mixed)
            if mixed:
                raise RuntimeError(
                    "DejaGnu did not use only the selected native driver/frontend hashes"
                )
        if (out / "unexpected-compiler.log").exists() or any(
            r.get("forbidden_children") or "returncode" not in r for r in rs
        ):
            raise RuntimeError(
                "unexpected alternate compiler or incomplete provenance; see traces"
            )
        if child.returncode not in (0, 1) or counts["ERROR"]:
            raise RuntimeError(
                "DejaGnu reported an infrastructure error; see original logs"
            )
        report["status"] = (
            "test-failures"
            if child.returncode or any(counts[k] for k in ("FAIL", "XPASS", "UNRESOLVED"))
            else "no-applicable-tests" if no_applicable
            else "incomplete" if report["selected_without_results"] or counts["UNTESTED"]
            else "passed"
        )
    except (OSError, ValueError, RuntimeError, sp.SubprocessError) as e:
        report["error"] = str(e)
    finally:
        audit.write(out / "report.json", report)
    print(f"DejaGnu {report['status']}: {out/'report.json'}")
    return report["status"] != "passed"


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--gcc-source", required=True, type=Path)
    p.add_argument("--out", required=True, type=Path)
    p.add_argument("--runtest", default="runtest")
    p.add_argument("--expect-library-dir", type=Path)
    p.add_argument("--include-dir", type=Path)
    p.add_argument("--hostcc", default="gcc")
    p.add_argument("--cc")
    p.add_argument("--baseline", action="store_true")
    p.add_argument(
        "--mode",
        choices=("smoke", "c23-compile", "vetted-run", "custom-compile", *PROFILES),
        default="smoke",
    )
    p.add_argument("--case", action="append", default=[])
    p.add_argument("--shard", default="1/1", metavar="INDEX/COUNT")
    p.add_argument("--timeout", type=float, default=300)
    a = p.parse_args()
    if bool(a.cc) == a.baseline:
        p.error("choose exactly one of --cc AIRCC and --baseline")
    if a.mode == "custom-compile" and not a.case:
        p.error("--case is required for custom-compile")
    if a.case and a.mode != "custom-compile" and a.mode not in PROFILES:
        p.error("--case selects exact cases only in custom-compile or profile modes")
    shard = re.fullmatch(r"([1-9][0-9]*)/([1-9][0-9]*)", a.shard)
    if not shard or int(shard[1]) > int(shard[2]):
        p.error("--shard must be INDEX/COUNT with 1 <= INDEX <= COUNT")
    a.shard = tuple(map(int, shard.groups()))
    if a.shard != (1, 1) and a.mode not in PROFILES:
        p.error("--shard is available in profile modes only")
    return run(a)


if __name__ == "__main__":
    sys.exit(main())
