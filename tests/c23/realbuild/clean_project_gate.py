#!/usr/bin/env python3
"""Build pinned, unmodified TinyCC or Linux with AIR; --baseline is a separate GCC run.

Produces build.log, invocations/*.json, exec traces and report.json in a NEW directory.
The wrapper records successful and failed probes. In candidate mode any external
C frontend process is disqualifying, even when configure absorbs its exit code.
GNU as/ld are allowed; codegen must occur inside the independent frontend.
"""

import argparse
import ast
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import stat
import struct
import subprocess as sp
import sys
import threading
import uuid

REVS = {
    "tinycc": "79ba990875c3c316f8cd06672896063e38f40887",
    "linux": "adc218676eef25575469234709c2d87185ca223a",
}
MARKER = "AIR-C23-GATE: PID1 alive"


def digest(path):
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def write(path, obj):
    path.write_text(json.dumps(obj, indent=2) + "\n")


def llvm_path(value):
    name = Path(value).name.lower()
    return (
        name.endswith((".ll", ".bc"))
        or name.startswith(
            ("llvm2air", "llvm_snapshot", "libllvm.", "libllvm-", "libllvmlite")
        )
        or "/llvmlite/" in value.lower()
    )


def assembler(name):
    return name == "as" or name.endswith("-as")


def host_link_driver(exe):
    return (
        re.search(r"(^|-)(gcc|g\+\+|c\+\+|cc)(-[\d.]+)?$", Path(exe).name) is not None
    )


def host_metadata_query(args):
    # GCC.dg probes this exact runtime library path. No input files or other
    # flags are accepted through the metadata exception.
    return args == ["-print-file-name=libgcc_s.so"]


def forbidden(exe, args):
    name = Path(exe).name
    if llvm_path(exe) or any(llvm_path(v) for v in args):
        return True
    if re.search(
        r"(^|-)(clang(\+\+)?|llc|opt|llvm-as|llvm-dis|llvm-link)(-[\d.]+)?$", name
    ):
        return True
    if re.search(r"(^|-)(cc1(plus)?|cpp|chibicc|tcc)(-[\d.]+)?$", name):
        return True
    if name == "airc":
        return True
    if host_link_driver(exe):
        if host_metadata_query(args):
            return False
        # Hosted executables may need distro CRT search paths via the GCC
        # link driver. Never give it any source, assembly, stdin, or opaque
        # response arguments, including generated files from the frontend.
        if any(
            s in ("-E", "-S", "-c", "-fsyntax-only", "-cc1", "-x", "-")
            or s.startswith(("@", "-x"))
            or s.endswith((".c", ".i", ".s", ".S", ".bc", ".ll", ".cc", ".cpp", ".cxx"))
            for s in args
        ):
            return True
        return not any(s.endswith((".o", ".a", ".so", ".lo")) for s in args)
    return False


def elf_code_bytes(file):
    """Sum SHF_EXECINSTR section sizes; a data-only TU need not use the code emitter."""
    with open(file, "rb") as f:
        h = f.read(64)
        if h[:4] != b"\x7fELF" or h[4] not in (1, 2) or h[5] != 1:
            raise ValueError(f"not a little-endian ELF object: {file}")
        wide = h[4] == 2
        shoff = struct.unpack_from("<Q" if wide else "<I", h, 40 if wide else 32)[0]
        entsize, n = struct.unpack_from("<HH", h, 58 if wide else 46)
        if not n or entsize < (64 if wide else 40):
            raise ValueError(f"unsupported/no ELF section table: {file}")
        f.seek(shoff)
        total = 0
        for _ in range(n):
            sh = f.read(entsize)
            if struct.unpack_from("<Q" if wide else "<I", sh, 8)[0] & 4:
                total += struct.unpack_from(
                    "<Q" if wide else "<I", sh, 32 if wide else 20
                )[0]
        return total


def wrapper(conf_path, args):
    conf = json.loads(Path(conf_path).read_text())
    out = Path(conf["out"])
    key = uuid.uuid4().hex
    flags = [*conf.get("flags", []), *args]
    # The legacy assembly-witness mode explicitly verifies GNU consumption.
    # The native witness instead verifies the exact frontend writing its
    # integrated object, with no external assembler process.
    if (conf.get("assembly_witness") and any(a.endswith((".c", ".i")) for a in args)
            and not any(a in flags for a in ("-fintegrated-as", "-fno-integrated-as",
                                             "-S", "-E", "-M", "-MM", "-fsyntax-only"))):
        flags.insert(0, "-fintegrated-as" if conf["assembly_witness"]=="integrated" else "-fno-integrated-as")
    command = [conf["cc"], *flags]
    env = os.environ.copy()
    # Audited builds deliberately require a separately executed, hashed
    # airc23-fe and consumption of its direct assembly output. Normal
    # single-TU AIRcc can use the embedded frontend; request the observable
    # subprocess route rather than weakening the provenance check.
    if conf["trace"]:
        env["AIRCC_NO_INPROC"] = "1"
    r = {
        "cwd": os.getcwd(),
        "argv": command,
        "role": conf["role"],
        "compiler_sha256": conf["sha256"],
    }
    target = out / "invocations" / f"{key}.json"
    write(target, r)
    bad = []
    if conf["trace"]:
        prefix = out / "traces" / key
        result = sp.run(
            [
                "strace",
                "-qq",
                "-ff",
                "-s",
                "131072",
                "-e",
                "trace=execve,execveat,open,creat,openat,openat2",
                "-e",
                "status=successful",
                "-o",
                str(prefix),
                "--",
                *command,
            ],
            env=env,
        )
        seen = False
        host_queries = []
        frontend_paths = set()
        driver_paths = set()
        link_driver = False
        gnu_ld = False
        assembly_products = set()
        native_products = set()
        native_writes = set()
        assembled_inputs = set()
        internal_inputs = set()
        internal_driver = False
        external_assembler = False
        for fn in prefix.parent.glob(prefix.name + ".*"):
            this_process_internal = False
            this_object = None
            for ln in fn.read_text(errors="replace").splitlines():
                if not ln.startswith(("execve(", "execveat(")):
                    if ln.startswith(("open(", "openat(", "openat2(", "creat(")):
                        path_match = re.match(
                            r'(?:open\(|creat\(|openat2?\([^,]+, )("(?:[^"\\]|\\.)*")',
                            ln,
                        )
                        if not path_match:
                            bad.append("unreadable file trace: " + ln[:160])
                            continue
                        touched = ast.literal_eval(path_match[1])
                        if this_process_internal and "O_RDONLY" in ln:
                            internal_inputs.add(touched)
                        if this_object==touched and ("O_WRONLY" in ln or "O_RDWR" in ln or ln.startswith("creat(")):
                            native_writes.add(touched)
                        if llvm_path(touched):
                            bad.append("opened LLVM intermediate/tool: " + touched)
                    continue
                m = re.search(
                    r'execve(?:at\([^,]+, |\()("(?:[^"\\]|\\.)*"), (\[.*\]), (?:0x[0-9a-f]+|NULL)',
                    ln,
                )
                if not m:
                    bad.append("unreadable exec trace: " + ln[:160])
                    continue
                exe = ast.literal_eval(m[1])
                av = ast.literal_eval(m[2])
                seen = True
                if host_link_driver(exe):
                    if host_metadata_query(av[1:]):
                        host_queries.append(exe + " " + shlex.join(av[1:]))
                    else:
                        link_driver = True
                if re.search(r"(^|-)ld(\.bfd|\.gold)?$", Path(exe).name):
                    gnu_ld = True
                this_process_internal = False
                this_object = None
                if Path(exe).name == "aircc":
                    driver_paths.add(exe)
                    mode = [flag for flag in av[1:] if flag in
                            ("-fintegrated-as", "-fno-integrated-as")]
                    this_process_internal = bool(mode and mode[-1] == "-fintegrated-as")
                    internal_driver |= this_process_internal
                if Path(exe).name == "airc23-fe":
                    frontend_paths.add(exe)
                    if "--emit-air-asm" in av and "-o" in av:
                        assembly_products.add(av[av.index("-o") + 1])
                    if "--emit-air-obj" in av and "-o" in av:
                        this_object=av[av.index("-o")+1]
                        native_products.add(this_object)
                        internal_driver=True
                if assembler(Path(exe).name):
                    assembled_inputs.update(av[1:])
                    external_assembler = True
                if forbidden(exe, av[1:]):
                    bad.append(exe + " " + shlex.join(av[1:]))
        r["native_frontends"] = {p: digest(p) for p in frontend_paths}
        r["air_driver_programs"] = {p: digest(p) for p in driver_paths}
        r["direct_air_assembly"] = sorted(assembly_products)
        if internal_driver and external_assembler:
            bad.append("external assembler executed in integrated-assembler mode")
        r["assembler_mode"] = "integrated" if internal_driver else "external"
        r["integrated_air_objects"]=sorted(native_products & native_writes)
        r["assembled_air_outputs"] = sorted(
            assembly_products & (internal_inputs if internal_driver else assembled_inputs)
        )
        # Distinguish "the driver ran" from "the independent frontend and the
        # AIR machine-code emitter handled this translation unit". Headers and
        # globals-only units may yield objects with no executable sections.
        if result.returncode == 0 and any(x.endswith((".c", ".i")) for x in args):
            if not frontend_paths:
                bad.append("no airc23-fe process for successful C translation")
            generating = not any(
                opt in args for opt in ("-E", "-M", "-MM", "-fsyntax-only")
            )
            # Explicit old oracle mode still demands its independent text
            # witness. Default native mode accepts only a successfully
            # opened direct object in the traced frontend process.
            native_mode=conf.get("assembly_witness")!="external" and conf.get("assembly_witness") is not True
            witnessed_object=native_mode and r["integrated_air_objects"]
            if generating and not assembly_products and not witnessed_object:
                bad.append("no direct airc23-fe --emit-air-asm -o assembly output or integrated object witness")
            if generating and "-S" not in args and not (r["assembled_air_outputs"] or witnessed_object):
                bad.append("no assembler consumption of the direct AIR assembly or integrated object witness")
            if generating and "-S" not in args and conf.get("assembly_witness")=="integrated":
                if not witnessed_object or external_assembler:
                    bad.append("integrated object witness requires direct native output and no external assembler")
            if (
                "-c" in args
                and "-o" in args
                and not any(
                    opt in args for opt in ("-E", "-M", "-MM", "-S", "-fsyntax-only")
                )
            ):
                output = args[args.index("-o") + 1]
                if output != "/dev/null":
                    try:
                        if (
                            elf_code_bytes(output) > 0
                            and not (r["assembled_air_outputs"] or witnessed_object)
                        ):
                            bad.append(
                                "code-bearing object without direct AIR assembly: "
                                + output
                            )
                    except (OSError, ValueError, struct.error) as e:
                        bad.append(str(e))
        r["host_link_driver"] = link_driver
        r["host_metadata_queries"] = host_queries
        r["gnu_ld"] = gnu_ld
        if result.returncode == 0 and link_driver and not gnu_ld:
            bad.append("host link driver did not run GNU ld")
        if not seen:
            bad.append("no successful exec events recorded")
    else:
        result = sp.run(command, env=env)
    r["compiler_returncode"] = result.returncode
    r["forbidden_children"] = bad
    # Keep compiler probe return codes distinct from a provenance failure.
    r["returncode"] = 126 if bad else result.returncode
    if bad:
        print("project gate: forbidden compiler/provenance: " + bad[0], file=sys.stderr)
    write(target, r)
    return r["returncode"]


def mk_wrapper(out, cc, role, flags, trace, *, assembly_witness=False):
    conf = out / ("conf-" + role + ".json")
    cc = str(Path(cc).resolve(strict=True))
    write(
        conf,
        dict(
            out=str(out), cc=cc, flags=flags, role=role, sha256=digest(cc), trace=trace,
            assembly_witness=assembly_witness,
        ),
    )
    exe = out / ("cc-" + role)
    # Kbuild may invoke wrappers minutes later. Freeze this script so edits in
    # the development checkout cannot affect the remainder of an active run.
    script_file = out / "audit-frontend.py"
    if not script_file.exists():
        script_file.write_bytes(Path(__file__).read_bytes())
    script = str(script_file)
    exe.write_text(
        "#!/bin/sh\nexec "
        + shlex.join([sys.executable, script, "--invoke", str(conf)])
        + ' "$@"\n'
    )
    exe.chmod(0o755)
    return str(exe)


def initramfs(out, run):
    # The boot oracle is identical in both arms. No host-compiled C object is
    # linked into the kernel. A tiny standalone x86-64 ELF checks PID 1.
    a = out / "init.s"
    a.write_text(f""".globl _start
.text
_start: mov $39,%eax
 syscall
 cmp $1,%eax
 jne fail
 mov $1,%eax
 mov $1,%edi
 lea text(%rip),%rsi
 mov $len,%edx
 syscall
1: mov $34,%eax
 syscall
 jmp 1b
fail: mov $60,%eax
 mov $1,%edi
 syscall
.section .rodata
text: .ascii "{MARKER}\\n"
.set len,.-text
""")
    run(["as", "--64", a, "-o", out / "init.o"])
    run(["ld", "-m", "elf_x86_64", "-o", out / "init", out / "init.o"])
    buf = bytearray()
    for i, (name, mode, raw, maj, minr) in enumerate(
        [
            ("dev", stat.S_IFDIR | 0o755, b"", 0, 0),
            ("dev/console", stat.S_IFCHR | 0o600, b"", 5, 1),
            ("init", stat.S_IFREG | 0o755, (out / "init").read_bytes(), 0, 0),
            ("TRAILER!!!", 0, b"", 0, 0),
        ],
        1,
    ):
        nb = name.encode() + b"\0"
        fields = (i, mode, 0, 0, 1, 0, len(raw), 0, 0, maj, minr, len(nb), 0)
        buf.extend(("070701" + "".join(f"{x:08x}" for x in fields)).encode() + nb)
        buf.extend(b"\0" * (-len(buf) % 4))
        buf.extend(raw)
        buf.extend(b"\0" * (-len(buf) % 4))
    f = out / "initramfs.cpio"
    f.write_bytes(buf)
    return f


def qemu_boot(out, kernel, run):
    archive = initramfs(out, run)
    log = out / "boot.log"
    with log.open("wb") as f:
        proc = sp.Popen(
            [
                "qemu-system-x86_64",
                "-accel",
                "tcg",
                "-machine",
                "pc",
                "-m",
                "256M",
                "-smp",
                "1",
                "-nodefaults",
                "-display",
                "none",
                "-monitor",
                "none",
                "-serial",
                "stdio",
                "-no-reboot",
                "-no-shutdown",
                "-kernel",
                kernel,
                "-initrd",
                archive,
                "-append",
                "console=ttyS0,115200 rdinit=/init panic=-1",
            ],
            stdin=sp.DEVNULL,
            stdout=sp.PIPE,
            stderr=sp.STDOUT,
        )
        expired = threading.Event()

        def stop():
            expired.set()
            proc.kill()

        timeout = threading.Timer(90, stop)
        timeout.start()
        try:
            for line in proc.stdout:
                f.write(line)
                f.flush()
                if line.rstrip(b"\r\n") == MARKER.encode():
                    return
        finally:
            timeout.cancel()
            proc.kill()
            proc.wait()
        raise RuntimeError(f"no PID 1 marker in {log} (timeout={expired.is_set()})")


def audit_kbuild(out, build, target, host, boot="bzimage"):
    outputs = {"target": set(), "host": set()}
    for r in records(out):
        args = r["argv"]
        if (
            r.get("returncode") == 0
            and "-o" in args
            and any(x.endswith(".c") for x in args)
        ):
            outputs[r["role"]].add(
                (Path(r["cwd"]) / args[args.index("-o") + 1]).resolve()
            )
    # These are host programs (or their constituent objects), not target code.
    # Do not let a CC/HOSTCC mixup pass simply because a .cmd contains HOSTCC.
    generators = {
        "scripts/sorttable",
        "usr/gen_init_cpio",
        "lib/gen_crc32table",
        "drivers/tty/vt/conmakehash",
        "arch/x86/boot/mkcpustr",
        "arch/x86/boot/tools/build",
        "arch/x86/boot/compressed/mkpiggy",
        "arch/x86/entry/vdso/vdso2c",
        "scripts/basic/fixdep",
        "scripts/mod/mk_elfconfig",
        "scripts/mod/symsearch.o",
        "scripts/mod/sumversion.o",
        "scripts/mod/modpost.o",
        "scripts/mod/file2alias.o",
    }
    audited = []
    host_objects = []
    for record in build.rglob(".*.cmd"):
        text = record.read_text(errors="replace")
        m = re.search(r"^source_(\S+) := (.+\.c)$", text, re.M)
        if not m:
            continue
        actual = (build / m[1]).resolve()
        key = str(actual.relative_to(build))
        # tools/build uses cmd_, scripts/Kbuild uses savedcmd_.
        cmd = next(
            (x for x in text.splitlines() if x.startswith(("savedcmd_", "cmd_"))), ""
        )
        if (
            host in cmd
            and actual in outputs["host"]
            and (
                key in generators
                or key.startswith(
                    ("tools/objtool/", "arch/x86/tools/relocs_", "scripts/kconfig/")
                )
            )
        ):
            host_objects.append(key)
            continue
        if target not in cmd or actual not in outputs["target"]:
            raise RuntimeError("unaccounted Kbuild C object " + key)
        audited.append(key)
    entry_object = (
        "arch/x86/platform/pvh/enlighten.o"
        if boot == "pvh"
        else "arch/x86/boot/compressed/string.o"
    )
    if not {"init/main.o", "kernel/sched/core.o", entry_object} <= set(audited):
        raise RuntimeError("incomplete target audit")
    return sorted(audited), sorted(host_objects)


def air_source_dirs(export):
    """Find the compiler module in a monorepo or an archived standalone AIR."""
    for air in (export / "compiler", export):
        if not (air / "CMakeLists.txt").is_file():
            continue
        for c23 in (air / "c23", air / "tools" / "c23"):
            if (c23 / "frontend/main.c").is_file():
                return air, c23
    raise RuntimeError("exported AIR tree has no native C23 frontend")


def bind_bootstrap(proof, cc, env):
    report = json.loads(proof.read_text())
    if (
        report.get("result") != "passed"
        or report.get("native_driver_in_plan") is not True
        or report.get("stage2_to_stage3_differences") != []
    ):
        raise RuntimeError(
            "provided bootstrap proof is not a successful native fixed point"
        )
    stage2 = report["stages"]["stage2"]["digests"]
    stage3 = report["stages"]["stage3"]["digests"]
    if not stage2 or stage2 != stage3:
        raise RuntimeError("bootstrap fixed-point artifact receipts disagree")
    driver = Path(cc).resolve(strict=True)
    frontend = driver.with_name("airc23-fe")
    if digest(driver) != stage3.get("aircc") or digest(frontend) != stage3.get(
        "airc23-fe"
    ):
        raise RuntimeError("compiler files do not match the fixed-point stage")
    _, c23 = air_source_dirs(proof.parent / "source")
    bundle = c23 / "frontend/include"
    if not bundle.is_dir():
        raise RuntimeError("fixed-point compiler's bundled headers not found")
    for key in list(env):
        if key.startswith(("AIRCC_", "AIRC23_")):
            env.pop(key)
    env["AIRC23_INCLUDE"] = str(bundle)
    return {
        "revision": report["revision"],
        "report_sha256": digest(proof),
        "driver": {str(driver): digest(driver)},
        "frontend": {str(frontend): digest(frontend)},
    }


def wrong_stage(record, proof):
    if record.get("role") != "target":
        return False
    drivers = record.get("air_driver_programs", {})
    fronts = record.get("native_frontends", {})
    return (
        record.get("compiler_returncode") == 0 or bool(drivers) or bool(fronts)
    ) and (drivers != proof["driver"] or (bool(fronts) and fronts != proof["frontend"]))


def run_gate(a):
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    src = out / "source"
    build = out / "build"
    src.mkdir()
    build.mkdir()
    (out / "invocations").mkdir()
    (out / "traces").mkdir()
    env = os.environ.copy()
    env.update(
        LC_ALL="C",
        KBUILD_BUILD_TIMESTAMP="Thu Jan  1 00:00:00 UTC 1970",
        KBUILD_BUILD_USER="air",
        KBUILD_BUILD_HOST="gate",
    )
    for k in (
        "CC",
        "HOSTCC",
        "CFLAGS",
        "CPPFLAGS",
        "CXXFLAGS",
        "LDFLAGS",
        "MAKEFLAGS",
        "KCONFIG_CONFIG",
        "CROSS_COMPILE",
        "LLVM",
        "COMPILER_PATH",
        "GCC_EXEC_PREFIX",
        "KCFLAGS",
        "KBUILD_OUTPUT",
    ):
        env.pop(k, None)
    log = (out / "build.log").open("w", buffering=1)
    report = {
        "project": a.project,
        "revision": REVS[a.project],
        "arm": "gcc-baseline" if a.baseline else "candidate",
        "linux_boot": a.linux_boot if a.project == "linux" else None,
        "stages": [],
        "result": "failed",
    }

    def run(args, cwd=None):
        cmd = list(map(str, args))
        print("+ " + shlex.join(cmd), file=log)
        sp.run(cmd, cwd=cwd or out, env=env, stdout=log, stderr=sp.STDOUT, check=True)

    def stage(s):
        report["stages"].append(s)
        write(out / "report.json", report)

    try:
        # Git archive only the requested commit, not .git, local patches, or stale objects.
        with sp.Popen(
            ["git", "-C", a.repo, "archive", REVS[a.project]],
            stdout=sp.PIPE,
            stderr=log,
        ) as arch:
            sp.run(["tar", "-x", "-C", src], stdin=arch.stdout, check=True)
            arch.stdout.close()
            if arch.wait():
                raise RuntimeError("git archive failed")
        stage("pinned source exported")
        gcc = shutil.which(a.hostcc)
        cc = shutil.which(a.cc) if a.cc else gcc
        if not cc or not gcc:
            raise RuntimeError("compiler executable not found")
        if a.bootstrap_proof:
            report["bootstrap"] = bind_bootstrap(
                a.bootstrap_proof.resolve(strict=True), cc, env
            )
        if not a.baseline and os.path.samefile(gcc, cc):
            raise RuntimeError("candidate must not be the host compiler")
        # 6.12's x86 boot decompressor omits an explicit standard. Modern GCC
        # defaults to GNU23, where its bool typedef is an error. Pin GNU11 on
        # both arms; Kbuild's own later -std=... continues to take precedence.
        target = mk_wrapper(
            out,
            cc,
            "target",
            (["-std=gnu11"] if a.project == "linux" else []) + a.cc_arg,
            not a.baseline,
            assembly_witness="integrated" if not a.baseline and a.project == "tinycc" else False,
        )
        host = mk_wrapper(out, gcc, "host", [], False)
        report["target_sha256"] = digest(Path(cc))
        if a.project == "tinycc":
            run(["../source/configure", "--cc=" + target], build)
            stage("upstream configure passed")
            run(["make", "-j" + str(a.jobs), "ONE_SOURCE=no"], build)
            stage("native TinyCC built")
            lib = subprocess_output(["ar", "t", build / "libtcc.a"]).splitlines()
            expected = {x for x in lib if x.endswith(".o")} | {"tcc.o"}
            r = records(out)
            outputs = {
                Path(x["argv"][x["argv"].index("-o") + 1]).name
                for x in r
                if x.get("returncode") == 0
                and "-c" in x["argv"]
                and "-o" in x["argv"]
                and any(s.endswith(".c") for s in x["argv"])
            }
            if (
                not {"tcc.o", "tccpp.o", "tccgen.o", "libtcc.o"} <= expected
                or expected - outputs
            ):
                raise RuntimeError(
                    "missing per-object compiler records: "
                    + str(sorted(expected - outputs))
                )
            report["target_object_files"] = sorted(expected)
            run(["make", "test"], build)
            stage("upstream make test passed")
            report["tcc_sha256"] = digest(build / "tcc")
        else:
            args = [
                "make",
                "-C",
                src,
                "O=" + str(build),
                "ARCH=x86_64",
                "CC=" + target,
                "HOSTCC=" + host,
            ]
            run(args + ["tinyconfig"])
            opts = [
                "64BIT",
                "TTY",
                "PRINTK",
                "SERIAL_8250",
                "SERIAL_8250_CONSOLE",
                "BLK_DEV_INITRD",
                "BINFMT_ELF",
                "SERIAL_EARLYCON",
            ]
            if a.linux_boot == "pvh":
                opts.extend(["HYPERVISOR_GUEST", "PVH"])
            run(
                [
                    src / "scripts/config",
                    "--file",
                    build / ".config",
                    *sum((["-e", k] for k in opts), []),
                ]
            )
            run(args + ["olddefconfig"])
            cfg = (build / ".config").read_text()
            missing = [k for k in opts if "CONFIG_" + k + "=y\n" not in cfg]
            if missing:
                raise RuntimeError("unresolved kernel options: " + str(missing))
            stage("configured 64-bit x86 serial/ELF/initramfs")
            goal = "vmlinux" if a.linux_boot == "pvh" else "bzImage"
            run(args + ["-j" + str(a.jobs), goal])
            stage(f"{goal} linked")
            report["target_object_files"], report["host_tool_objects"] = audit_kbuild(
                out, build, target, host, a.linux_boot
            )
            if a.linux_boot == "pvh" and any(
                key.startswith("arch/x86/boot/")
                for key in report["target_object_files"]
            ):
                raise RuntimeError(
                    "PVH gate unexpectedly built the legacy C boot/setup target"
                )
            image = build / (
                "vmlinux" if a.linux_boot == "pvh" else "arch/x86/boot/bzImage"
            )
            report[goal + "_sha256"] = digest(image)
            report["config_sha256"] = digest(build / ".config")
            qemu_boot(out, image, run)
            stage("TCG boot reached PID 1")
        if any(
            r.get("forbidden_children") or "returncode" not in r for r in records(out)
        ):
            raise RuntimeError("incomplete or forbidden subprocess provenance")
        if report.get("bootstrap") and any(
            wrong_stage(r, report["bootstrap"]) for r in records(out)
        ):
            raise RuntimeError(
                "target translation used a different compiler generation than the bootstrap proof"
            )
        report["result"] = "passed"
    except (OSError, ValueError, RuntimeError, sp.SubprocessError) as e:
        report["error"] = str(e)
    finally:
        r = records(out)
        report["target_invocations"] = sum(x["role"] == "target" for x in r)
        report["host_invocations"] = sum(x["role"] == "host" for x in r)
        report["forbidden_invocations"] = sum(
            bool(x.get("forbidden_children")) for x in r
        )
        if report.get("bootstrap"):
            report["incorrect_native_stage_invocations"] = sum(
                wrong_stage(x, report["bootstrap"]) for x in r
            )
        write(out / "report.json", report)
        log.close()
    print(f"{a.project}: {report['result']} ({out/'report.json'})")
    return report["result"] != "passed"


def records(out):
    return [json.loads(p.read_text()) for p in (out / "invocations").glob("*.json")]


def subprocess_output(args):
    return sp.check_output(args, text=True)


if __name__ == "__main__":
    if len(sys.argv) > 2 and sys.argv[1] == "--invoke":
        sys.exit(wrapper(sys.argv[2], sys.argv[3:]))
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("project", choices=REVS)
    p.add_argument("--repo", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--cc")
    p.add_argument("--hostcc", default="gcc")
    p.add_argument(
        "--bootstrap-proof",
        type=Path,
        help="bind target toolchain and headers to a passing self-host report",
    )
    p.add_argument(
        "--linux-boot",
        choices=("bzimage", "pvh"),
        default="bzimage",
        help="choose legacy bzImage or 64-bit ELF PVH boot (Linux only)",
    )
    p.add_argument(
        "--cc-arg",
        action="append",
        default=[],
        help="additional target compiler option (repeatable); use --cc-arg=-f...",
    )
    p.add_argument("--baseline", action="store_true")
    p.add_argument("-j", "--jobs", type=int, default=5)
    a = p.parse_args()
    if bool(a.cc) == a.baseline:
        p.error("choose exactly one: --cc AIR_DRIVER or --baseline")
    if a.baseline and a.bootstrap_proof:
        p.error("--bootstrap-proof belongs only to a candidate")
    if a.project != "linux" and a.linux_boot != "bzimage":
        p.error("--linux-boot applies only to Linux")
    sys.exit(run_gate(a))
