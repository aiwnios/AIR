#!/usr/bin/env python3
"""Reproducible end-to-end verification for the Wasm-hosted AIRcc WASI pilot.

Compiles compiler/tests/c23/wasi_pilot/fixture.c inside Node's WASI preview1
runner using airc23-fe.wasm (C23 frontend + libair x86-64 codegen + IAS ELF
emitter, all in-process with zero host compiler calls), then links and runs the
emitted x86-64 ELF object outside WASI with harness.c and compares results,
symbols, and relocations against native AIRcc (IAS and GAS) and GCC.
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


def frontend_flags_for_opt(opt: str) -> list[str]:
    base = ["-std=c23", "-ffreestanding", "-nostdinc", opt]
    if opt == "-O1":
        return [*base, "--prune-orphan-statics", "--air-schedule=fast"]
    if opt == "-O2":
        return [
            *base,
            "--prune-orphan-statics",
            "--optimize-switches",
            "--forward-local-stores",
            "--prefer-c-fallthrough",
            "-foptimize-sibling-calls",
            "--air-schedule=egraph",
        ]
    return base


def normalize_opt(raw: str) -> list[str]:
    if raw == "all":
        return ["-O0", "-O1", "-O2"]
    val = raw if raw.startswith("-") else f"-{raw}"
    if val not in ("-O0", "-O1", "-O2"):
        raise ValueError(f"unsupported --opt value: {raw}")
    return [val]


def main() -> int:
    here = Path(__file__).resolve().parent
    repo_root = here.parents[3]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--work-dir",
        type=Path,
        default=Path("/tmp/neon-wasi-aircc-pilot"),
        help="Disposable build and test directory under /tmp",
    )
    parser.add_argument("--wasi-fe", type=Path, help="Path to prebuilt airc23-fe.wasm")
    parser.add_argument("--native-aircc", type=Path, help="Path to prebuilt native aircc")
    parser.add_argument("--native-fe", type=Path, help="Path to prebuilt native airc23-fe")
    parser.add_argument("--gcc", default="gcc", help="Host GCC compiler")
    parser.add_argument("--node", default="node", help="Node.js binary with node:wasi")
    parser.add_argument(
        "--opt",
        default="all",
        help="Optimization tier: O0, O1, O2, -O0, -O1, -O2, or all (default: all)",
    )
    parser.add_argument("--skip-build", action="store_true", help="Reuse existing binaries in --work-dir")
    args = parser.parse_args()
    opt_levels = normalize_opt(args.opt)

    work = args.work_dir.resolve()
    work.mkdir(parents=True, exist_ok=True)
    compiler_dir = repo_root / "compiler"

    native_build = work / "build-native"
    wasi_build = work / "build-wasi"
    wasi_fe = args.wasi_fe or (wasi_build / "airc23-fe.wasm")
    native_aircc = args.native_aircc or (native_build / "aircc")
    native_fe = args.native_fe or (native_build / "airc23-fe")

    if not args.skip_build:
        if not native_aircc.exists() or not native_fe.exists():
            run([
                "cmake", "-S", str(compiler_dir), "-B", str(native_build), "-G", "Ninja",
                "-DAIR_BUILD_C23=ON", "-DAIR_BUILD_TESTS=OFF", "-DCMAKE_BUILD_TYPE=Release",
            ])
            run(["cmake", "--build", str(native_build), "--target", "aircc", "airc23-fe"])

        if not wasi_fe.exists():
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
            run(["cmake", "--build", str(wasi_build), "--target", "airc23-fe"], env=env)

    # 1. Verify WASI binary imports are strictly wasi_snapshot_preview1.
    imports = inspect_wasm_imports(wasi_fe)
    non_wasi = [imp for imp in imports if not imp.startswith("wasi_snapshot_preview1.")]
    if non_wasi:
        raise RuntimeError(f"airc23-fe.wasm has non-WASI imports: {non_wasi}")
    print(f"[check] {wasi_fe} size={wasi_fe.stat().st_size} bytes, imports={len(imports)} (all wasi_snapshot_preview1)")

    fixture_src = here / "fixture.c"
    harness_src = here / "harness.c"
    runner_js = here / "run_wasi.mjs"

    for opt in opt_levels:
        print(f"\n=== Tier {opt} ===")
        # 2. Stage fixture into isolated guest work directory.
        out_dir = work / f"run_{opt.lstrip('-')}"
        if out_dir.exists():
            shutil.rmtree(out_dir)
        out_dir.mkdir(parents=True)
        guest_fixture = out_dir / "fixture.c"
        shutil.copy2(fixture_src, guest_fixture)

        fe_flags = frontend_flags_for_opt(opt)
        driver_flags = ["-std=c23", "-ffreestanding", "-nostdinc", opt]

        # 3. Compile inside WASI runner (both .s and .o via actual AIR backend + IAS).
        wasi_s = out_dir / "wasi_aircc.s"
        wasi_o = out_dir / "wasi_aircc.o"
        run([
            args.node, str(runner_js),
            f"--dir=/work={out_dir}",
            str(wasi_fe),
            *fe_flags, "--emit-air-asm",
            "-o", "/work/wasi_aircc.s", "/work/fixture.c",
        ])
        run([
            args.node, str(runner_js),
            f"--dir=/work={out_dir}",
            str(wasi_fe),
            *fe_flags, "--emit-air-obj",
            "-o", "/work/wasi_aircc.o", "/work/fixture.c",
        ])

        # 4. Compile natively with native airc23-fe, native aircc (-fintegrated-as & GAS), and GCC.
        native_fe_s = out_dir / "native_fe.s"
        native_fe_o = out_dir / "native_fe_ias.o"
        native_aircc_ias_o = out_dir / "native_aircc_ias.o"
        native_aircc_gas_o = out_dir / "native_aircc_gas.o"
        gcc_o = out_dir / "gcc.o"

        run([str(native_fe), *fe_flags, "--emit-air-asm", "-o", str(native_fe_s), str(guest_fixture)])
        run([str(native_fe), *fe_flags, "--emit-air-obj", "-o", str(native_fe_o), str(guest_fixture)])
        run([str(native_aircc), *driver_flags, "-fintegrated-as", "-c", "-o", str(native_aircc_ias_o), str(guest_fixture)])
        run([str(native_aircc), *driver_flags, "-fno-integrated-as", "-c", "-o", str(native_aircc_gas_o), str(guest_fixture)])
        run([args.gcc, "-std=c23", "-ffreestanding", "-nostdinc", "-fPIC", opt, "-c", "-o", str(gcc_o), str(guest_fixture)])

        # 5. Check assembly and ELF object parity between WASI-hosted and native AIRcc.
        wasi_s_sha = sha256_file(wasi_s)
        native_s_sha = sha256_file(native_fe_s)
        wasi_o_sha = sha256_file(wasi_o)
        native_fe_o_sha = sha256_file(native_fe_o)
        native_aircc_ias_sha = sha256_file(native_aircc_ias_o)

        print(f"[parity] wasi_aircc.s       sha256={wasi_s_sha[:16]}... ({wasi_s.stat().st_size} B)")
        print(f"[parity] native_fe.s        sha256={native_s_sha[:16]}... ({native_fe_s.stat().st_size} B)")
        print(f"[parity] wasi_aircc.o       sha256={wasi_o_sha[:16]}... ({wasi_o.stat().st_size} B)")
        print(f"[parity] native_fe_ias.o    sha256={native_fe_o_sha[:16]}... ({native_fe_o.stat().st_size} B)")
        print(f"[parity] native_aircc_ias.o sha256={native_aircc_ias_sha[:16]}... ({native_aircc_ias_o.stat().st_size} B)")

        if wasi_s_sha != native_s_sha:
            raise RuntimeError(f"{opt}: WASI-hosted AIR assembly differs from native airc23-fe assembly")
        if wasi_o_sha != native_fe_o_sha:
            raise RuntimeError(f"{opt}: WASI-hosted AIR ELF object differs from native airc23-fe --emit-air-obj")
        if wasi_o_sha != native_aircc_ias_sha:
            raise RuntimeError(f"{opt}: WASI-hosted AIR ELF object differs from native aircc -fintegrated-as -c")
        print(f"[parity] PASS ({opt}): WASI-hosted airc23-fe.wasm ELF .o is byte-for-byte identical to native aircc -fintegrated-as!")

        # 6. Link and execute each object outside WASI with the fixed native harness.
        targets = [
            ("wasi_aircc", wasi_o),
            ("native_aircc_ias", native_aircc_ias_o),
            ("native_aircc_gas", native_aircc_gas_o),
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
        print(f"[runtime] PASS ({opt}): all 4 linked native executables produced identical output:")
        for line in ref_out.splitlines():
            print(f"  {line}")

        # 7. Compare key ABI symbols and relocations across all 4 objects.
        expected_global_syms = {
            "air_pilot_calls": ("OBJECT", "GLOBAL", "DEF"),
            "air_pilot_adjust": ("FUNC", "GLOBAL", "DEF"),
            "air_pilot_eval": ("FUNC", "GLOBAL", "DEF"),
            "air_pilot_host_bias": ("NOTYPE", "GLOBAL", "UND"),
        }
        for label, syms in symbols_by_target.items():
            for name, expected in expected_global_syms.items():
                got = syms.get(name)
                if got != expected:
                    raise RuntimeError(f"{opt}/{label}: symbol {name} mismatch: got {got}, expected {expected}")
            rels = relocs_by_target[label]
            rel_syms = {sym for _, _, sym in rels}
            if "air_pilot_host_bias" not in rel_syms:
                raise RuntimeError(f"{opt}/{label}: missing relocation against air_pilot_host_bias: {rels}")
            print(f"[elf] {label:18s} global_syms=OK relocs={[(t, s) for _, t, s in rels]}")

        if relocs_by_target["wasi_aircc"] != relocs_by_target["native_aircc_gas"]:
            raise RuntimeError(
                f"{opt}: relocation mismatch between WASI IAS and native GAS:\n"
                f"  WASI IAS: {relocs_by_target['wasi_aircc']}\n"
                f"  GAS:      {relocs_by_target['native_aircc_gas']}"
            )
        print(f"[elf] PASS ({opt}): WASI IAS relocations match native AIRcc (IAS and GAS) 100%!")

    print("\n[result] ALL CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
