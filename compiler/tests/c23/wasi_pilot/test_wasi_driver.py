#!/usr/bin/env python3
"""Standalone reproducible build/run test for the WASI-hosted aircc driver.

Builds native aircc and WASI aircc.wasm (at most 2 build jobs), verifies
strictly wasi_snapshot_preview1 imports, compiles driver_fixture.c with
`aircc -c -O0/-O2 -o out.o input.c` inside Node's WASI preview1 runner,
compares emitted bytes, ELF symbols, relocations, and externally linked native
execution against native AIRcc (IAS and GAS) and GCC, and verifies explicit
rejection, deterministic exit status, and cleanup for unsupported modes/flags.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path


def run(cmd: list[str], *, env: dict[str, str] | None = None, check: bool = True) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(cmd, text=True, capture_output=True, env=env)
    if check and proc.returncode != 0:
        raise RuntimeError(
            f"command failed (exit {proc.returncode}): {' '.join(cmd)}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    return proc


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def inspect_wasm_imports(wasm_path: Path) -> list[str]:
    proc = run(["wasm-objdump", "-x", str(wasm_path)])
    imports: list[str] = []
    in_imports = False
    for line in proc.stdout.splitlines():
        if line.startswith("Import["):
            in_imports = True
            continue
        if in_imports:
            if not line.startswith(" - "):
                break
            m = re.search(r"<- ([^ ]+)$", line.strip())
            if m:
                imports.append(m.group(1))
    return imports


def parse_symbols(obj_path: Path) -> dict[str, tuple[str, str, str]]:
    """Return {name: (type, bind, ndx_kind)} for non-empty named symbols."""
    proc = run(["readelf", "-Ws", str(obj_path)])
    syms: dict[str, tuple[str, str, str]] = {}
    for line in proc.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 8 and parts[0].endswith(":") and parts[0][:-1].isdigit():
            sym_type = parts[3]
            bind = parts[4]
            ndx = "UND" if parts[6] == "UND" else "DEF"
            name = parts[7]
            if name:
                syms[name] = (sym_type, bind, ndx)
    return syms


def parse_relocs(obj_path: Path) -> list[tuple[str, str, str]]:
    """Return list of (section, reloc_type, sym_name) from readelf -Wr."""
    proc = run(["readelf", "-Wr", str(obj_path)])
    relocs: list[tuple[str, str, str]] = []
    current_sec = ""
    for line in proc.stdout.splitlines():
        m_sec = re.match(r"^Relocation section '([^']+)'", line)
        if m_sec:
            current_sec = m_sec.group(1)
            continue
        parts = line.split()
        if len(parts) >= 5 and re.fullmatch(r"[0-9a-fA-F]+", parts[0]):
            rel_type = parts[2]
            sym_name = parts[4]
            relocs.append((current_sec, rel_type, sym_name))
    return relocs


def run_wasi_driver(
    node: str, runner_js: Path, work_dir: Path, wasi_aircc: Path, driver_args: list[str], *, check: bool = True
) -> subprocess.CompletedProcess[str]:
    return run(
        [node, str(runner_js), f"--dir=/work={work_dir}", str(wasi_aircc), *driver_args],
        check=check,
    )


def expect_reject(
    label: str,
    node: str,
    runner_js: Path,
    work_dir: Path,
    wasi_aircc: Path,
    driver_args: list[str],
    expected_substr: str,
    absent_path: Path | None = None,
) -> None:
    proc = run_wasi_driver(node, runner_js, work_dir, wasi_aircc, driver_args, check=False)
    if proc.returncode != 1:
        raise RuntimeError(
            f"[reject/{label}] expected exit code 1, got {proc.returncode}\n"
            f"args: {driver_args}\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    if expected_substr not in proc.stderr:
        raise RuntimeError(
            f"[reject/{label}] expected {expected_substr!r} in stderr, got:\n{proc.stderr}"
        )
    if absent_path is not None and absent_path.exists():
        raise RuntimeError(f"[reject/{label}] expected no stray output file at {absent_path}")
    print(f"[reject] PASS {label:24s} -> exit=1 ({proc.stderr.strip().splitlines()[0]})")


def main() -> int:
    here = Path(__file__).resolve().parent
    repo_root = here.parents[3]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--work-dir",
        type=Path,
        default=Path("/tmp/aiwn-wasi-driver-test"),
        help="Disposable build and test directory under /tmp",
    )
    parser.add_argument("--wasi-aircc", type=Path, help="Path to prebuilt aircc.wasm")
    parser.add_argument("--native-aircc", type=Path, help="Path to prebuilt native aircc")
    parser.add_argument("--gcc", default="gcc", help="Host GCC compiler")
    parser.add_argument("--node", default="node", help="Node.js binary with node:wasi")
    parser.add_argument("--jobs", type=int, default=2, help="Max build jobs (default: 2)")
    parser.add_argument("--skip-build", action="store_true", help="Reuse existing binaries in --work-dir")
    args = parser.parse_args()

    work = args.work_dir.resolve()
    work.mkdir(parents=True, exist_ok=True)
    compiler_dir = repo_root / "compiler"

    native_build = work / "build-native"
    wasi_build = work / "build-wasi"
    wasi_aircc = args.wasi_aircc or (wasi_build / "aircc.wasm")
    native_aircc = args.native_aircc or (native_build / "aircc")

    if not args.skip_build:
        jobs = str(max(1, min(args.jobs, 2)))
        if not native_aircc.exists():
            run([
                "cmake", "-S", str(compiler_dir), "-B", str(native_build), "-G", "Ninja",
                "-DAIR_BUILD_C23=ON", "-DAIR_BUILD_TESTS=OFF", "-DCMAKE_BUILD_TYPE=Release",
            ])
            run(["cmake", "--build", str(native_build), "-j", jobs, "--target", "aircc", "airc23-fe"])

        if not wasi_aircc.exists():
            em_cache = work / "em-cache"
            if not em_cache.exists():
                host_cache = Path.home() / ".cache" / "emscripten"
                if host_cache.exists():
                    shutil.copytree(host_cache, em_cache)
                else:
                    em_cache.mkdir(parents=True, exist_ok=True)
            env = os.environ.copy()
            env["EM_CACHE"] = str(em_cache)
            run([
                "emcmake", "cmake", "-S", str(compiler_dir), "-B", str(wasi_build), "-G", "Ninja",
                "-DAIR_BUILD_C23=ON", "-DAIR_BUILD_TOOLS=OFF", "-DAIR_BUILD_TESTS=OFF",
                "-DCMAKE_BUILD_TYPE=Release",
            ], env=env)
            run(["cmake", "--build", str(wasi_build), "-j", jobs, "--target", "aircc"], env=env)

    # 1. Verify aircc.wasm imports are strictly wasi_snapshot_preview1.
    imports = inspect_wasm_imports(wasi_aircc)
    non_wasi = [imp for imp in imports if not imp.startswith("wasi_snapshot_preview1.")]
    if non_wasi:
        raise RuntimeError(f"aircc.wasm has non-WASI imports: {non_wasi}")
    print(f"[check] {wasi_aircc} size={wasi_aircc.stat().st_size} bytes, imports={len(imports)} (all wasi_snapshot_preview1)")
    print(f"[imports] {', '.join(imports)}")

    fixture_src = here / "driver_fixture.c"
    harness_src = here / "driver_harness.c"
    runner_js = here / "run_wasi.mjs"

    # 2. Check driver query flags and dry-run (-###).
    q_dir = work / "run_queries"
    if q_dir.exists():
        shutil.rmtree(q_dir)
    q_dir.mkdir(parents=True)
    shutil.copy2(fixture_src, q_dir / "driver_fixture.c")

    ver = run_wasi_driver(args.node, runner_js, q_dir, wasi_aircc, ["--version"])
    if "aircc 0.2" not in ver.stdout:
        raise RuntimeError(f"unexpected --version output: {ver.stdout!r}")
    mach = run_wasi_driver(args.node, runner_js, q_dir, wasi_aircc, ["-dumpmachine"])
    if mach.stdout.strip() != "x86_64-unknown-linux-gnu":
        raise RuntimeError(f"unexpected -dumpmachine output: {mach.stdout!r}")
    dry = run_wasi_driver(
        args.node, runner_js, q_dir, wasi_aircc,
        ["-###", "-c", "-O2", "-o", "/work/dry.o", "/work/driver_fixture.c"],
    )
    if "--emit-air-obj" not in dry.stderr or "--air-schedule=egraph" not in dry.stderr:
        raise RuntimeError(f"unexpected -### output:\n{dry.stderr}")
    if (q_dir / "dry.o").exists():
        raise RuntimeError("-### unexpectedly created output file")
    print("[queries] PASS: --version, -dumpmachine, and -### verified")

    # 3. Compile with `aircc -c -O0/-O2 -o out.o input.c` and compare parity & execution.
    for opt in ("-O0", "-O2"):
        print(f"\n=== Driver Tier {opt} ===")
        out_dir = work / f"run_{opt.lstrip('-')}"
        if out_dir.exists():
            shutil.rmtree(out_dir)
        out_dir.mkdir(parents=True)
        guest_fixture = out_dir / "driver_fixture.c"
        shutil.copy2(fixture_src, guest_fixture)

        wasi_o = out_dir / "wasi_driver.o"
        native_ias_o = out_dir / "native_aircc_ias.o"
        native_gas_o = out_dir / "native_aircc_gas.o"
        gcc_o = out_dir / "gcc.o"

        run_wasi_driver(
            args.node, runner_js, out_dir, wasi_aircc,
            ["-c", opt, "-o", "/work/wasi_driver.o", "/work/driver_fixture.c"],
        )
        run([str(native_aircc), "-fintegrated-as", "-c", opt, "-o", str(native_ias_o), str(guest_fixture)])
        run([str(native_aircc), "-fno-integrated-as", "-c", opt, "-o", str(native_gas_o), str(guest_fixture)])
        run([args.gcc, "-std=c23", "-ffreestanding", "-nostdinc", "-fPIC", opt, "-c", "-o", str(gcc_o), str(guest_fixture)])

        wasi_sha = sha256_file(wasi_o)
        native_ias_sha = sha256_file(native_ias_o)
        print(f"[parity] wasi_driver.o      sha256={wasi_sha[:16]}... ({wasi_o.stat().st_size} B)")
        print(f"[parity] native_aircc_ias.o sha256={native_ias_sha[:16]}... ({native_ias_o.stat().st_size} B)")
        if wasi_sha != native_ias_sha:
            raise RuntimeError(f"{opt}: WASI aircc.wasm ELF .o differs from native aircc -fintegrated-as -c")
        print(f"[parity] PASS ({opt}): WASI aircc.wasm -c {opt} is byte-for-byte identical to native aircc -fintegrated-as!")

        targets = [
            ("wasi_driver", wasi_o),
            ("native_aircc_ias", native_ias_o),
            ("native_aircc_gas", native_gas_o),
            ("gcc", gcc_o),
        ]
        outputs: dict[str, str] = {}
        symbols_by_target: dict[str, dict[str, tuple[str, str, str]]] = {}
        relocs_by_target: dict[str, list[tuple[str, str, str]]] = {}

        for label, obj in targets:
            exe = out_dir / f"run_{label}"
            run([args.gcc, str(harness_src), str(obj), "-o", str(exe)])
            res = run([str(exe)])
            outputs[label] = res.stdout
            symbols_by_target[label] = parse_symbols(obj)
            relocs_by_target[label] = parse_relocs(obj)

        ref_out = outputs["gcc"]
        for label, out in outputs.items():
            if out != ref_out:
                raise RuntimeError(f"{opt}: runtime output mismatch for {label}:\nGOT:\n{out}\nEXPECTED:\n{ref_out}")
        print(f"[runtime] PASS ({opt}): all 4 externally linked native binaries produced identical output:")
        for line in ref_out.splitlines():
            print(f"  {line}")

        expected_global_syms = {
            "driver_invocations": ("OBJECT", "GLOBAL", "DEF"),
            "driver_clamp_arith": ("FUNC", "GLOBAL", "DEF"),
            "driver_compute": ("FUNC", "GLOBAL", "DEF"),
            "driver_host_scale": ("NOTYPE", "GLOBAL", "UND"),
        }
        for label, syms in symbols_by_target.items():
            for name, expected in expected_global_syms.items():
                got = syms.get(name)
                if got != expected:
                    raise RuntimeError(f"{opt}/{label}: symbol {name} mismatch: got {got}, expected {expected}")
            rels = relocs_by_target[label]
            rel_syms = {sym for _, _, sym in rels}
            if "driver_host_scale" not in rel_syms:
                raise RuntimeError(f"{opt}/{label}: missing relocation against driver_host_scale: {rels}")
            print(f"[elf] {label:18s} global_syms=OK relocs={[(t, s) for _, t, s in rels]}")

        if relocs_by_target["wasi_driver"] != relocs_by_target["native_aircc_gas"]:
            raise RuntimeError(
                f"{opt}: relocation mismatch between WASI aircc and native GAS:\n"
                f"  WASI aircc: {relocs_by_target['wasi_driver']}\n"
                f"  GAS:        {relocs_by_target['native_aircc_gas']}"
            )
        print(f"[elf] PASS ({opt}): WASI aircc relocations match native AIRcc (IAS and GAS) 100%!")

    # 4. Bounded standard options parity (-std=c23 -ffreestanding -nostdinc -D -I -fno-omit-frame-pointer -Wall -Werror).
    print("\n=== Bounded Standard Options Parity ===")
    opt_dir = work / "run_std_opts"
    if opt_dir.exists():
        shutil.rmtree(opt_dir)
    (opt_dir / "inc").mkdir(parents=True)
    (opt_dir / "inc" / "extra.h").write_text("#define EXTRA_MACRO 1\n")
    shutil.copy2(fixture_src, opt_dir / "driver_fixture.c")
    std_flags = [
        "-std=c23", "-ffreestanding", "-nostdinc",
        "-DDRIVER_BONUS=7", "-fno-omit-frame-pointer", "-Wall", "-Werror",
        "-c", "-O2",
    ]
    wasi_std_o = opt_dir / "wasi_std.o"
    native_std_o = opt_dir / "native_std.o"
    gcc_std_o = opt_dir / "gcc_std.o"
    run_wasi_driver(
        args.node, runner_js, opt_dir, wasi_aircc,
        [*std_flags, "-I/work/inc", "-include", "/work/inc/extra.h", "-o", "/work/wasi_std.o", "/work/driver_fixture.c"],
    )
    run([
        str(native_aircc), "-fintegrated-as", *std_flags,
        f"-I{opt_dir / 'inc'}", "-include", str(opt_dir / "inc" / "extra.h"),
        "-o", str(native_std_o), str(opt_dir / "driver_fixture.c"),
    ])
    run([
        args.gcc, "-std=c23", "-ffreestanding", "-nostdinc", "-fPIC", "-DDRIVER_BONUS=7",
        "-c", "-O2", "-o", str(gcc_std_o), str(opt_dir / "driver_fixture.c"),
    ])
    if sha256_file(wasi_std_o) != sha256_file(native_std_o):
        raise RuntimeError("bounded standard options: WASI aircc .o differs from native aircc -fintegrated-as")
    exe_wasi = opt_dir / "run_wasi_std"
    exe_gcc = opt_dir / "run_gcc_std"
    run([args.gcc, str(harness_src), str(wasi_std_o), "-o", str(exe_wasi)])
    run([args.gcc, str(harness_src), str(gcc_std_o), "-o", str(exe_gcc)])
    if run([str(exe_wasi)]).stdout != run([str(exe_gcc)]).stdout:
        raise RuntimeError("bounded standard options: runtime output mismatch vs GCC")
    print("[std-opts] PASS: bounded standard options match native aircc byte-for-byte and GCC at runtime!")

    # 5. Explicit rejections, deterministic error status (exit 1), and cleanup.
    print("\n=== Explicit Rejections & Cleanup ===")
    rej_dir = work / "run_rejects"
    if rej_dir.exists():
        shutil.rmtree(rej_dir)
    rej_dir.mkdir(parents=True)
    shutil.copy2(fixture_src, rej_dir / "a.c")
    shutil.copy2(fixture_src, rej_dir / "b.c")
    (rej_dir / "dummy.s").write_text(".text\nret\n")
    (rej_dir / "dummy.o").write_bytes(b"\x7fELF\x02\x01\x01\x00" + b"\x00" * 56)
    (rej_dir / "broken.c").write_text("int bad(void) { return ; }\n")

    expect_reject(
        "driver-linking", args.node, runner_js, rej_dir, wasi_aircc,
        ["-O2", "-o", "/work/a.out", "/work/a.c"],
        "linking is not supported",
        absent_path=rej_dir / "a.out",
    )
    expect_reject(
        "multi-source", args.node, runner_js, rej_dir, wasi_aircc,
        ["-c", "-O2", "/work/a.c", "/work/b.c"],
        "single C translation unit",
    )
    expect_reject(
        "linker-option", args.node, runner_js, rej_dir, wasi_aircc,
        ["-c", "-O2", "-lm", "-o", "/work/bad.o", "/work/a.c"],
        "linker options are not supported",
        absent_path=rej_dir / "bad.o",
    )
    expect_reject(
        "elf-input", args.node, runner_js, rej_dir, wasi_aircc,
        ["-c", "-o", "/work/bad.o", "/work/dummy.o"],
        "ELF/archive inputs are not supported",
        absent_path=rej_dir / "bad.o",
    )
    expect_reject(
        "asm-input", args.node, runner_js, rej_dir, wasi_aircc,
        ["-c", "-o", "/work/bad.o", "/work/dummy.s"],
        "assembly inputs are not supported",
        absent_path=rej_dir / "bad.o",
    )
    expect_reject(
        "stage-S", args.node, runner_js, rej_dir, wasi_aircc,
        ["-S", "-O2", "-o", "/work/a.s", "/work/a.c"],
        "only -c object compilation is supported",
        absent_path=rej_dir / "a.s",
    )
    expect_reject(
        "stage-E", args.node, runner_js, rej_dir, wasi_aircc,
        ["-E", "-o", "/work/a.i", "/work/a.c"],
        "only -c object compilation is supported",
        absent_path=rej_dir / "a.i",
    )
    expect_reject(
        "fno-integrated-as", args.node, runner_js, rej_dir, wasi_aircc,
        ["-c", "-fno-integrated-as", "-o", "/work/bad.o", "/work/a.c"],
        "-fno-integrated-as",
        absent_path=rej_dir / "bad.o",
    )
    expect_reject(
        "tool-override", args.node, runner_js, rej_dir, wasi_aircc,
        ["-c", "--air-fe=/bin/true", "-o", "/work/bad.o", "/work/a.c"],
        "external tool and runtime overrides",
        absent_path=rej_dir / "bad.o",
    )
    expect_reject(
        "lto-flag", args.node, runner_js, rej_dir, wasi_aircc,
        ["-c", "-O2", "-flto=thin", "-o", "/work/bad.o", "/work/a.c"],
        "LTO is not supported",
        absent_path=rej_dir / "bad.o",
    )
    expect_reject(
        "dep-generation", args.node, runner_js, rej_dir, wasi_aircc,
        ["-c", "-MMD", "-o", "/work/bad.o", "/work/a.c"],
        "dependency generation is not supported",
        absent_path=rej_dir / "bad.o",
    )
    expect_reject(
        "linker-query", args.node, runner_js, rej_dir, wasi_aircc,
        ["-print-libgcc-file-name"],
        "host linker queries are not supported",
    )
    expect_reject(
        "unsupported-flag", args.node, runner_js, rej_dir, wasi_aircc,
        ["-c", "--totally-unsupported-flag", "-o", "/work/bad.o", "/work/a.c"],
        "unsupported option",
        absent_path=rej_dir / "bad.o",
    )
    expect_reject(
        "syntax-error-cleanup", args.node, runner_js, rej_dir, wasi_aircc,
        ["-c", "-O2", "-o", "/work/broken.o", "/work/broken.c"],
        "error:",
        absent_path=rej_dir / "broken.o",
    )
    expect_reject(
        "missing-input-cleanup", args.node, runner_js, rej_dir, wasi_aircc,
        ["-c", "-O2", "-o", "/work/missing.o", "/work/no_such_file.c"],
        "error:",
        absent_path=rej_dir / "missing.o",
    )

    print("\n[result] ALL WASI AIRCC DRIVER CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
