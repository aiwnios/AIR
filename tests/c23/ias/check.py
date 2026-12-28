#!/usr/bin/env python3
"""Independent Linux x86-64 acceptance gates for AIRcc's opt-in assembler."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import tempfile

HERE = Path(__file__).resolve().parent


def run(cmd, *, cwd, env=None, ok=True):
    cmd = [str(x) for x in cmd]
    p = sp.run(cmd, cwd=cwd, env=env, stdout=sp.PIPE, stderr=sp.PIPE,
               text=True, errors="replace", timeout=60)
    if ok and p.returncode:
        raise RuntimeError(f"{cmd}: exit {p.returncode}\n{p.stdout}{p.stderr}")
    return p


class Gate:
    def __init__(self, root, candidate, control, trace):
        self.root, self.candidate, self.control, self.trace = root, candidate, control, trace
        self.count = 0
        self.guard = root / "forbidden"
        self.guard.mkdir()
        self.marker = root / "external-as-invoked"
        # Catch both the configured executable and accidental 'as' PATH fallback.
        shim = self.guard / "as"
        shim.write_text('#!/bin/sh\nprintf "%s\\n" "$0" >> "$IAS_TRAP_LOG"\nexit 91\n')
        shim.chmod(0o755)
        for name in ("x86_64-linux-gnu-as", "x86_64-pc-linux-gnu-as"):
            (self.guard / name).symlink_to(shim)
        self.env = dict(os.environ, PATH=str(self.guard) + os.pathsep + os.environ["PATH"],
                        IAS_TRAP_LOG=str(self.marker), AIRCC_AS=str(shim))

    def air(self, *args, fail=False, disabled=None):
        self.count += 1
        self.marker.unlink(missing_ok=True)
        strict = not self.control or disabled
        prefix = []
        log = self.root / f"exec-{self.count}.log"
        if strict and self.trace:
            prefix = ["strace", "-qq", "-f", "-e", "trace=execve,execveat", "-s", "4096",
                      "-o", log, "--"]
        cmd = prefix + [disabled or self.candidate] + (["-fintegrated-as"] if disabled else []) + list(args)
        result = run(cmd, cwd=self.root, env=self.env if strict else None, ok=False)
        if strict and self.marker.exists():
            raise RuntimeError("external assembler invoked: " + self.marker.read_text())
        if strict and self.trace:
            lines = log.read_text()
            if "execve(" not in lines:
                raise RuntimeError("exec tracing did not record compiler")
            for line in lines.splitlines():
                m = re.search(r'\bexecve(?:at)?\((?:[^,]+,\s*)?"([^"]+)"', line)
                if m and re.fullmatch(r'(?:[\w.+-]+-)?as(?:-\d+(?:\.\d+)*)?', Path(m[1]).name):
                    raise RuntimeError(f"attempted external assembler exec: {line}")
        if (result.returncode != 0) != fail:
            raise RuntimeError(f"{cmd}: unexpected exit {result.returncode}\n{result.stderr}{result.stdout}")
        if fail and not (result.stderr + result.stdout).strip():
            raise RuntimeError(f"{cmd}: rejected without a diagnostic")
        return True

    def c(self, source, out, *flags):
        self.air("-std=gnu11", "-O2", *flags, "-c", source, "-o", out)

    def checked_reject(self, source, *extra, disabled=None):
        dst = self.root / "must-not-exist.o"
        dst.unlink(missing_ok=True)
        self.air(*extra, "-c", source, "-o", dst, fail=True, disabled=disabled)
        if dst.exists():
            raise RuntimeError(f"rejected source left an output file: {dst}")


def mixed(g, host):
    """Ordinary C from both compilers, in both directions across a DSO boundary."""
    d = g.root
    for role in ("provider", "consumer"):
        if role == "provider":
            g.c(HERE / "provider.c", "obj.o", "-fPIC")
        else:
            run([host, "-O2", "-fPIC", "-c", HERE / "provider.c", "-o", "obj.o"], cwd=d)
        sym = run(["readelf", "-Ws", "obj.o"], cwd=d).stdout
        for pattern in (r'OBJECT\s+GLOBAL\s+HIDDEN\s+\d+\s+private_table$',
                        r'FUNC\s+WEAK\s+DEFAULT\s+\d+\s+choice$',
                        r'\S+\s+WEAK\s+DEFAULT\s+UND\s+optional$'):
            if not re.search(pattern, sym, re.M):
                raise RuntimeError(f"symbol mismatch {pattern}:\n{sym}")
        # Section flags and relocation legality are checked by a real dynamic linker.
        section = run(["readelf", "-SW", "obj.o"], cwd=d).stdout
        if not re.search(r'\s\.rodata\s+PROGBITS\s+.*?\sA\s', section):
            raise RuntimeError("missing non-writable allocated .rodata")
        run([host, "-shared", "-Wl,-z,text", "obj.o", "-o", "libfixture.so"], cwd=d)
        for override in (False, True):
            flags = ["-DOVERRIDE"] if override else []
            if role == "consumer":
                g.c(HERE / "consumer.c", "main.o", "-fPIE", *flags)
            else:
                run([host, "-O2", "-fPIE", *flags, "-c", HERE / "consumer.c", "-o", "main.o"], cwd=d)
            run([host, "-pie", "main.o", "-L.", "-lfixture", "-Wl,-z,text,-rpath,$ORIGIN", "-o", "app"], cwd=d)
            run([d / "app"], cwd=d)


def tls(g, host):
    src = HERE.parent / "tls"
    d = g.root
    run([host, "-std=c23", "-O2", src / "dynamic.c", "-pthread", "-ldl", "-o", "loader"], cwd=d)
    for ours in ("provider", "consumer"):
        for role in ("provider", "consumer"):
            obj = role + ".o"
            flags = ["-std=c23", "-O2", "-fPIC", "-c", src / (role + ".c"), "-o", obj]
            if role == ours:
                g.air(*flags)
            else:
                run([host, *flags], cwd=d)
            reloc = run(["readelf", "-rW", obj], cwd=d).stdout
            if 'R_X86_64_TLSGD' not in reloc:
                raise RuntimeError(f"missing TLSGD relocation in {obj}")
        run([host, "-shared", "-Wl,-z,text,-soname,libprovider.so", "provider.o", "-o", "libprovider.so"], cwd=d)
        run([host, "-shared", "-Wl,-z,text,-rpath,$ORIGIN", "consumer.o", "-L.", "-lprovider", "-o", "libconsumer.so"], cwd=d)
        run([d / "loader", "./libconsumer.so"], cwd=d)


def frames(g, host):
    d = g.root
    g.air("-c", HERE / "frames.S", "-o", "frame.o")
    output = run(["readelf", "--debug-dump=frames", "frame.o"], cwd=d).stdout
    for item in ("FDE", "DW_CFA_def_cfa_register: r6 (rbp)", "DW_CFA_def_cfa_offset: 16"):
        if item not in output:
            raise RuntimeError(f"unwind rule not found: {item}\n{output}")
    run([host, HERE / "frames.c", "frame.o", "-o", "frame-check"], cwd=d)
    run([d / "frame-check"], cwd=d)


def debug_snapshot(app, cwd):
    """Compare decoded metadata rather than assembler-specific DWARF bytes."""
    phdr = run(["readelf", "-lW", app], cwd=cwd).stdout
    sections = run(["readelf", "-SW", app], cwd=cwd).stdout
    if "GNU_EH_FRAME" not in phdr or any(
        not re.search(r"\s" + re.escape(section) + r"\s+PROGBITS\s", sections)
        for section in (".eh_frame", ".eh_frame_hdr", ".debug_info", ".debug_line")
    ):
        raise RuntimeError(f"missing EH frame/header or debug sections: {app}")
    syms = run(["nm", "-S", "--defined-only", app], cwd=cwd).stdout
    fdes = run(["readelf", "--debug-dump=frames-interp", app], cwd=cwd).stdout
    result = {}
    for symbol in ("gated_debug_leaf", "gated_debug_outer"):
        found = re.search(r"^([0-9a-f]+)\s+([0-9a-f]+)\s+[tT]\s+" + symbol + "$", syms, re.M)
        if not found:
            raise RuntimeError(f"missing function and size: {app} {symbol}")
        base, length = (int(x, 16) for x in found.groups())
        code = run(["objdump", "-d", "--no-show-raw-insn", "--disassemble=" + symbol, app], cwd=cwd).stdout
        pcs = [int(x, 16) for x in re.findall(r"^\s*([0-9a-f]+):\s+\S", code, re.M)]
        pcs = [pc for pc in pcs if base <= pc < base + length]
        if len(pcs) < 3 or pcs[0] != base:
            raise RuntimeError(f"missing function instructions: {app} {symbol}")
        located = run(["addr2line", "-f", "-e", app, *[hex(pc) for pc in pcs]], cwd=cwd).stdout.splitlines()
        if len(located) != 2 * len(pcs):
            raise RuntimeError(f"incomplete addr2line result: {app} {symbol}: {located}")
        lines = []
        for pc, name, loc in zip(pcs, located[::2], located[1::2]):
            m = re.search(r"(?:^|/)debug-unwind\.c:([1-9]\d*)(?:\s|$)", loc)
            if name != symbol or not m:
                raise RuntimeError(f"bad addr2line mapping: {app} {pc:#x}: {name} {loc}")
            lines.append((pc - base, int(m[1])))
        if len({line for _, line in lines}) < 2:
            raise RuntimeError(f"no line changes inside {symbol}: {app} {lines}")
        rows = None
        for match in re.finditer(r"FDE cie=[0-9a-f]+ pc=([0-9a-f]+)\.\.([0-9a-f]+)\n([^\n]*(?:\n[^\n]+)*)", fdes):
            start, end = (int(x, 16) for x in match.groups()[:2])
            if start != base or end != base + length:
                continue
            rows = [(int(pc, 16) - base, tuple(rule.split()))
                    for pc, rule in re.findall(r"^([0-9a-f]+)\s+(.+)$", match[3], re.M)]
            break
        if not rows or rows[0][0] != 0 or len({rule[0] for _, rule in rows}) < 2:
            raise RuntimeError(f"missing or trivial FDE covering {symbol} in {app}\n{fdes}")
        result[symbol] = lines, rows
    return result


def debug_c(g, host):
    d = g.root
    for pic, mode, elf_kind in (("-fPIE", "-pie", "DYN"), ("-fno-pie", "-no-pie", "EXEC")):
        opts = ["-std=gnu11", "-O2", "-g", "-fasynchronous-unwind-tables", pic]
        flags = [*opts, "-c", HERE / "debug-unwind.c"]
        # The oracle is the same frontend with only the assembler switched, not
        # GCC's potentially different optimization/debug locations.
        g.air(*opts, "-S", HERE / "debug-unwind.c", "-o", "debug-gas.s")
        run(["as", "--64", "-o", "debug-gas.o", "debug-gas.s"], cwd=d)
        g.air(*flags, "-o", "debug-ias.o")
        snapshots = {}
        for backend in ("ias", "gas"):
            app = "debug-" + backend
            run([host, mode, "-O2", "-rdynamic", "-Wl,--eh-frame-hdr", HERE / "debug-host.c",
                 app + ".o", "-ldl", "-o", app], cwd=d)
            header = run(["readelf", "-hW", app], cwd=d).stdout
            if not re.search(r"Type:\s+" + elf_kind + r"\b", header):
                raise RuntimeError(f"wrong ELF executable type: {app} {mode}")
            run([d / app], cwd=d)
            snapshots[backend] = debug_snapshot(app, d)
        if snapshots["ias"] != snapshots["gas"]:
            raise RuntimeError(f"{mode}: IAS line/unwind rows differ from GNU assembler: {snapshots}")


def placement(g, host):
    out = g.root / "placement.o"
    out.unlink(missing_ok=True)
    g.c(HERE / "placement.c", out)
    run([host, out, "-o", "placement-check"], cwd=g.root)
    run([g.root / "placement-check"], cwd=g.root)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("aircc", type=Path)
    parser.add_argument("--host-cc", action="append", help="repeat to select mixed-link host compilers")
    parser.add_argument("--extended", action="store_true", help="require TLS, raw .S/CFI, and generated C DWARF/CFI")
    parser.add_argument("--disabled-aircc", type=Path, help="compiler built without integrated assembler")
    parser.add_argument("--external-control", action="store_true", help="calibrate positive fixtures against baseline, not an IAS test")
    parser.add_argument("--require-trace", action="store_true", help="fail if strace is unavailable or ptrace is blocked")
    a = parser.parse_args()
    hosts = a.host_cc or [c for c in ("gcc", "clang") if shutil.which(c)]
    if not hosts:
        parser.error("at least one host linker/compiler is required")
    with tempfile.TemporaryDirectory(prefix="air-ias-test-") as tmp:
        d = Path(tmp)
        trace = bool(shutil.which("strace")) and run(["strace", "-qq", "-o", d/"probe.log", "--", "true"], cwd=d, ok=False).returncode == 0
        if a.require_trace and not trace:
            parser.error("requested exec tracing unavailable")
        print("control: external assembler permitted" if a.external_control else
              "IAS: poisoned AIRCC_AS and PATH; exec tracing " + ("enabled" if trace else "unavailable"), flush=True)
        g = Gate(d, a.aircc.resolve(), a.external_control, trace)
        checks = [(f"{h}: mixed PIC/weak/rodata/callbacks", lambda h=h: mixed(g, h)) for h in hosts]
        checks += [("inline placement proof", lambda: placement(g,hosts[0]))]
        if a.extended:
            checks += [(f"{h}: TLS", lambda h=h: tls(g,h)) for h in hosts]
            checks += [("raw assembly: CFI", lambda: frames(g,hosts[0])),
                       ("generated C: PIE/non-PIE DWARF and live unwind", lambda: debug_c(g,hosts[0]))]
        for src in ("negative.s", "negative-inline.c"):
            checks += [(f"reject {src}", lambda src=src: g.checked_reject(HERE/src))]
        if not a.external_control:
            # Until implemented these switches must be rejected, never silently dropped.
            for flag in ("-m16", "-Wa,--fatal-warnings"):
                checks += [(f"unsupported {flag}", lambda flag=flag: g.checked_reject(HERE/"frames.c",flag))]
            if a.disabled_aircc:
                checks += [("build-time-disabled IAS", lambda: g.checked_reject(HERE/"frames.c",disabled=a.disabled_aircc.resolve()))]
        failed = 0
        for name, check in checks:
            try:
                check()
                print(f"PASS {name}")
            except (OSError, RuntimeError, sp.TimeoutExpired) as e:
                print(f"FAIL {name}: {e}")
                failed += 1
        print(f"{len(checks)-failed}/{len(checks)} checks passed")
        return int(bool(failed))


if __name__ == "__main__":
    raise SystemExit(main())
