#!/usr/bin/env python3
"""Rebuild the native compiler and verify that self-hosted output reaches a fixed point."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import json
import os
import shlex
import shutil
import subprocess as sp
import sys

import clean_project_gate as audit

TARGETS = {"air", "airc23-fe", "aircc", "airc23_native_core",
           "airc23_fe_embedded"}


def clean_env():
    env = os.environ.copy()
    for key in list(env):
        if key.startswith(("AIRCC_", "AIRC23_", "CMAKE_", "LC_")) or key in {
            "CC",
            "CFLAGS",
            "CPPFLAGS",
            "LDFLAGS",
            "COMPILER_PATH",
            "GCC_EXEC_PREFIX",
            "CPATH",
            "C_INCLUDE_PATH",
            "CPLUS_INCLUDE_PATH",
            "LD_PRELOAD",
            "LD_LIBRARY_PATH",
            "MAKEFLAGS",
        }:
            env.pop(key)
    env.update(LC_ALL="C", TZ="UTC", SOURCE_DATE_EPOCH="1")
    return env


def cmdlog(log, cmd, *, cwd, env, timeout):
    cmd = list(map(str, cmd))
    with log.open("wb") as handle:
        handle.write(("+ " + shlex.join(cmd) + "\n").encode())
        handle.flush()
        return sp.run(
            cmd, cwd=cwd, env=env, stdout=handle, stderr=sp.STDOUT, timeout=timeout
        ).returncode


def checked(log, cmd, *, cwd, env, timeout):
    code = cmdlog(log, cmd, cwd=cwd, env=env, timeout=timeout)
    if code:
        raise RuntimeError(f"command exit {code}: {log}")


def freeze(repo, rev, source, env):
    with sp.Popen(["git", "-C", repo, "archive", rev], stdout=sp.PIPE, env=env) as git:
        sp.run(["tar", "-xf", "-", "-C", source], stdin=git.stdout, check=True, env=env)
        git.stdout.close()
        if git.wait():
            raise RuntimeError("could not export frozen source")


def bootstrap_plan(stage0, source):
    """Use production CMake target closure, verify against both link plans."""
    units = {}
    for entry in json.loads((stage0 / "compile_commands.json").read_text()):
        args = entry.get("arguments") or shlex.split(entry["command"])
        root = Path(entry["directory"])
        obj = Path(args[args.index("-o") + 1])
        resolved = (root / obj).resolve()
        rel = resolved.relative_to(stage0)
        if len(rel.parts) < 3 or rel.parts[0] != "CMakeFiles":
            continue
        target = rel.parts[1].removesuffix(".dir")
        if target not in TARGETS:
            continue
        file = Path(entry["file"]).resolve()
        if file.suffix != ".c" or file.relative_to(source).as_posix() != Path(
            *rel.parts[2:]
        ).as_posix().removesuffix(".o"):
            raise RuntimeError(f"unexpected target object mapping {file} -> {rel}")
        if rel in units:
            raise RuntimeError(f"duplicate target object: {rel}")
        # Preserve the CMake compile flags exactly, dropping only the old
        # compiler, input pathname, and old output (which are supplied anew).
        flags = list(args[1:])
        oi = flags.index("-o")
        del flags[oi : oi + 2]
        if "-c" not in flags or str(file) not in flags:
            raise RuntimeError(f"unexpected CMake translation command: {entry}")
        flags.remove("-c")
        flags.remove(str(file))
        units[rel] = {"file": str(file), "flags": flags, "target": target}
    archive_cmd = shlex.split(
        (stage0 / "CMakeFiles/air.dir/link.txt").read_text().splitlines()[0]
    )
    groups = {"air": [Path(x) for x in archive_cmd if x.endswith(".c.o")]}
    links = {}
    for target in ("airc23-fe", "aircc"):
        path = stage0 / f"CMakeFiles/{target}.dir/link.txt"
        if target == "aircc" and not path.is_file():
            continue  # report exploratory old Python stage only
        argv = shlex.split(path.read_text())
        group = [Path(x) for x in argv if x.endswith(".c.o")]
        if not group or "-o" not in argv:
            raise RuntimeError(f"missing {target} link plan")
        groups[target] = group
        if target == "airc23-fe" and ("libair.a" not in argv or "-lm" not in argv):
            raise RuntimeError(
                "frontend link plan no longer links production libair and libm"
            )
        oi = argv.index("-o")
        del argv[oi : oi + 2]
        # CMake's link-dependency emitter writes stage0-specific Make data.
        links[target] = [
            x for x in argv[1:] if not x.startswith("-Wl,--dependency-file=")
        ]
    # CMake now builds the common frontend as an object library. Its exact
    # objects must be used by both the standalone and embedded frontend; the
    # two main.c compilations are distinct (the embedded entry is renamed).
    # Audit each closure, not just the union: a missing shared object or a
    # duplicate/misowned object in either link is still a hard failure.
    by_owner = {t: {p for p, u in units.items() if u["target"] == t}
                for t in TARGETS}
    core = by_owner["airc23_native_core"]
    embedded = by_owner["airc23_fe_embedded"]
    expected = {"air": by_owner["air"],
                "airc23-fe": by_owner["airc23-fe"] | core}
    if "aircc" in links:
        expected["aircc"] = by_owner["aircc"] | embedded | (core if embedded else set())
    seen = set().union(*(set(g) for g in groups.values()))
    if (len(groups["air"]) < 4 or len(groups["airc23-fe"]) < 5
            or seen != set(units) or set(groups) != set(expected)
            or (embedded and ("aircc" not in links or not core))):
        raise RuntimeError("CMake link closure differs from the translation unit plan")
    for target, group in groups.items():
        if len(group) != len(set(group)) or set(group) != expected[target]:
            raise RuntimeError(f"mixed, duplicated or missing object owners in target closure {target}")
    return units, groups, links


def launcher(source, previous, dst, native_driver):
    _, c23 = audit.air_source_dirs(source)
    frontend = previous / "airc23-fe"
    program = (
        [previous / "aircc"]
        if native_driver
        else [sys.executable, c23 / "native_driver.py"]
    )
    dst.write_text(
        "#!/bin/sh\nexport AIRC23_INCLUDE="
        + shlex.quote(str(c23 / "frontend/include"))
        + "\nexec "
        + shlex.join([*map(str, program), f"--air-fe={frontend}"])
        + ' "$@"\n'
    )
    dst.chmod(0o755)
    return dst


def new_stage(dir):
    dir.mkdir()
    for name in ("traces", "invocations", "logs"):
        (dir / name).mkdir()


def tests(stage, source, env, timeout, native_driver):
    _, c23 = audit.air_source_dirs(source)
    # The driver smoke explicitly checks its executable is native ELF. Preserve
    # that check by passing the actual binary, not the bootstrap shell wrapper.
    if native_driver:
        test_cc = stage / "aircc"
        env = dict(env, AIRC23_INCLUDE=str(c23 / "frontend/include"))
    else:
        test_cc = launcher(source, stage, stage / "compiler-under-test", False)
    suite = [
        (
            "native-smoke",
            [sys.executable, source / "tests/c23/native_smoke.py", test_cc],
        ),
        (
            "native-driver",
            [sys.executable, c23 / "native_driver_test.py", test_cc],
        ),
        (
            "native-pp",
            [sys.executable, source / "tests/c23/native_pp.py", "--cc", test_cc],
        ),
    ]
    return {
        name: cmdlog(
            stage / "logs" / (name + ".log"), cmd, cwd=stage, env=env, timeout=timeout
        )
        for name, cmd in suite
    }


def stage_build(stage, previous, source, plan, args, env):
    new_stage(stage)
    units, groups, links = plan
    archive = groups["air"]
    # Build each production object exactly once; shared frontend objects
    # remain separately witnessed in both link commands.
    objects = list(dict.fromkeys(o for group in groups.values() for o in group))
    native_driver = "aircc" in links
    driver = launcher(source, previous, stage / "bootstrap-driver", native_driver)
    cc = audit.mk_wrapper(stage, driver, "target", [], True, assembly_witness="integrated" if native_driver else False)

    def build(obj):
        spec = units[obj]
        relative_file = Path(spec["file"]).relative_to(source)
        dst = stage / obj
        dst.parent.mkdir(parents=True, exist_ok=True)
        # The standalone and embedded entry can compile the same source
        # with different definitions; keep their logs separate by object.
        log = stage / "logs" / (str(obj).replace("/", "_") + ".log")
        command = [cc, *args.cflag, *spec["flags"], "-c", spec["file"], "-o", dst]
        rc = cmdlog(log, command, cwd=stage, env=env, timeout=args.timeout)
        return str(relative_file), str(obj), rc, str(log.relative_to(stage))

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        compiled = list(pool.map(build, objects))
    prior = previous / "airc23-fe"
    prior_hash = audit.digest(prior)
    prior_driver = previous / "aircc"
    prior_driver_receipt = (
        {str(prior_driver): audit.digest(prior_driver)} if native_driver else None
    )
    receipts = {
        Path(r["argv"][r["argv"].index("-o") + 1]).resolve(): r
        for r in audit.records(stage)
        if "-o" in r["argv"]
    }
    results = []
    for file, obj, rc, log in compiled:
        actual = stage / obj
        receipt = receipts.get(actual)
        okay = bool(
            receipt
            and receipt.get("returncode") == 0
            and receipt.get("native_frontends") == {str(prior): prior_hash}
            and (
                not native_driver
                or receipt.get("air_driver_programs") == prior_driver_receipt
            )
            and (receipt.get("integrated_air_objects") if native_driver else receipt.get("assembled_air_outputs"))
            and actual.is_file()
        )
        results.append(dict(file=file, object=obj, result=rc, verified=okay, log=log))
    info = dict(
        compiler=str(prior),
        compiler_sha256=prior_hash,
        native_driver_receipt=prior_driver_receipt,
        translation_units=results,
        verified=sum(r["verified"] for r in results),
        expected=len(results),
        linked=False,
        tests={},
    )
    audit.write(stage / "stage.json", info)
    if info["verified"] != info["expected"]:
        return info
    checked(
        stage / "logs" / "archive.log",
        ["ar", "rcsD", stage / "libair.a", *(stage / x for x in archive)],
        cwd=stage,
        env=env,
        timeout=args.timeout,
    )
    for target, flags in links.items():
        link = [
            *(stage / f if Path(f) in objects or f == "libair.a" else f for f in flags)
        ]
        checked(
            stage / "logs" / f"link-{target}.log",
            [cc, *link, "-o", stage / target],
            cwd=stage,
            env=env,
            timeout=args.timeout,
        )
    if native_driver:
        link_receipts = [
            r
            for r in audit.records(stage)
            if r.get("compiler_returncode") == 0 and r.get("gnu_ld")
        ]
        linked = {
            r["argv"][r["argv"].index("-o") + 1]
            for r in link_receipts
            if r.get("returncode") == 0
            and r.get("air_driver_programs") == prior_driver_receipt
            and "-o" in r["argv"]
        }
        if linked != {str(stage / target) for target in links}:
            raise RuntimeError(
                f"{stage.name}: missing proven native-driver link invocation"
            )
    info["linked"] = True
    info["native_driver"] = native_driver
    info["digests"] = {
        str(p): audit.digest(stage / p) for p in [*objects, "libair.a", *links]
    }
    info["tests"] = tests(stage, source, env, args.timeout, native_driver)
    audit.write(stage / "stage.json", info)
    return info


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--repo", type=Path, required=True)
    p.add_argument("--rev", default="HEAD")
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--hostcc", default="gcc")
    p.add_argument("-j", "--jobs", type=int, default=5)
    p.add_argument("--timeout", type=float, default=180)
    p.add_argument(
        "--cflag",
        action="append",
        default=[],
        help="add an identical self-hosted-stage compile flag (repeatable, --cflag=-option)",
    )
    a = p.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    env = clean_env()
    source = out / "source"
    source.mkdir()
    stage0 = out / "stage0"
    report = {"result": "failed", "stages": {}}
    try:
        repo = a.repo.resolve()
        rev = sp.check_output(
            ["git", "-C", repo, "rev-parse", "--verify", a.rev + "^{commit}"],
            env=env,
            text=True,
        ).strip()
        report["revision"] = rev
        freeze(repo, rev, source, env)
        source, _ = audit.air_source_dirs(source)
        cc = shutil.which(a.hostcc)
        if not cc:
            raise RuntimeError("stage0 host compiler not found")
        checked(
            out / "configure.log",
            [
                "cmake",
                "-S",
                source,
                "-B",
                stage0,
                "-G",
                "Unix Makefiles",
                f"-DCMAKE_C_COMPILER={cc}",
                "-DCMAKE_C_FLAGS=-std=gnu11",
                "-DCMAKE_BUILD_TYPE=Release",
                "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
                "-DAIR_BUILD_C23=ON",
                "-DAIR_USE_MIMALLOC=OFF",
                "-DAIR_BUILD_TOOLS=ON",
                "-DAIR_BUILD_TESTS=OFF",
            ],
            cwd=out,
            env=env,
            timeout=a.timeout,
        )
        checked(
            out / "stage0-build.log",
            ["cmake", "--build", stage0, "--target", "aircc", "-j", a.jobs],
            cwd=out,
            env=env,
            timeout=a.timeout,
        )
        report["stages"]["stage0"] = {
            "compiler": cc,
            "frontend_sha256": audit.digest(stage0 / "airc23-fe"),
        }
        plan = bootstrap_plan(stage0, source)
        report["native_driver_in_plan"] = "aircc" in plan[2]
        for n in (1, 2, 3):
            d = out / f"stage{n}"
            info = stage_build(d, out / f"stage{n-1}", source, plan, a, env)
            report["stages"][d.name] = info
            audit.write(out / "report.json", report)
            if not info["linked"]:
                raise RuntimeError(
                    f"{d.name}: {info['verified']}/{info['expected']} translation units verified; no self-hosted compiler"
                )
        stage1, stage2, stage3 = (
            report["stages"][f"stage{n}"]["digests"] for n in (1, 2, 3)
        )

        def differences(a, b):
            return [k for k in sorted(a.keys() | b.keys()) if a.get(k) != b.get(k)]

        report["stage1_to_stage2_differences"] = differences(stage1, stage2)
        report["stage2_to_stage3_differences"] = differences(stage2, stage3)
        test_failures = {
            name: report["stages"][name]["tests"]
            for name in ("stage1", "stage2", "stage3")
            if not report["stages"][name]["tests"]
            or any(report["stages"][name]["tests"].values())
        }
        if test_failures:
            raise RuntimeError(f"bootstrap compiler smoke failed: {test_failures}")
        if not report["native_driver_in_plan"]:
            raise RuntimeError(
                "Python-era bootstrap is exploratory; the original C driver must also self-build"
            )
        # The host compiler's unspecified C argument-order choices can affect
        # stage 0's emission order (and thus stage 1 bytes). Once outputs come
        # from a self-built compiler, rebuilding it again must reproduce them.
        if report["stage2_to_stage3_differences"]:
            raise RuntimeError(
                "self-built compiler did not reach a byte-identical fixed point at stage2/stage3"
            )
        report["result"] = "passed"
    except (OSError, ValueError, RuntimeError, sp.SubprocessError) as e:
        report["error"] = str(e)
    finally:
        audit.write(out / "report.json", report)
    print(f"Self-host {report['result']}: {out / 'report.json'}")
    return report["result"] != "passed"


if __name__ == "__main__":
    sys.exit(main())
