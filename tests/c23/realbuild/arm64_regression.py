#!/usr/bin/env python3
"""AArch64 compiler regression corpus: AIRcc vs GCC, Clang and TinyCC.

Every available compiler arm builds the same pinned corpus (Lua, zlib,
TinyCC, cJSON and xxHash). The produced programs must agree on stdout, and
each arm records .text size, binary size, compile CPU and runtime in a
machine-readable receipt (JSON plus a Markdown table).

The script is meant for a native AArch64 Linux host. AIRcc itself is a
hosted x86-64 program today (cmake/AirC23.cmake rejects other hosts), so on
an arm64 runner it is supplied as a static x86-64 artifact executed through
qemu-x86_64 while targeting AArch64; the corpus binaries it produces still
run natively.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import resource
import shlex
import shutil
import signal
import subprocess as sp
import sys
import time

FIXTURES = Path(__file__).with_name("arm64_regression")
CORPUS_TSV = FIXTURES / "CORPUS.tsv"
ARM_HOSTS = ("aarch64", "arm64")
COMMON_FLAGS = ["-O2", "-std=gnu11", "-D_GNU_SOURCE"]


class Failure(RuntimeError):
    """A corpus step failed; `kind` classifies it for the receipt."""

    def __init__(self, message, kind="command"):
        super().__init__(message)
        self.kind = kind


def tail_lines(text, limit=12):
    """Last non-empty lines of compiler/linker output, for the receipt."""
    lines = [line for line in text.splitlines() if line.strip()]
    return "\n".join(lines[-limit:])


def log(message):
    print(message, flush=True)


def corpus_pins():
    pins = {}
    for line in CORPUS_TSV.read_text().splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        name, rev, url = line.split("\t")
        pins[name] = (rev, url)
    return pins


def build_env():
    env = dict(os.environ)
    env.update(LC_ALL="C", GIT_TERMINAL_PROMPT="0")
    return env


def run(argv, log_file, env, cwd=None, capture=False, timeout=600):
    argv = [str(x) for x in argv]
    command = shlex.join(argv)
    print("+ " + command, file=log_file, flush=True)
    if capture:
        p = sp.run(argv, cwd=cwd, env=env, stdout=sp.PIPE, stderr=sp.STDOUT,
                   timeout=timeout, check=False)
        output = p.stdout.decode(errors="replace") if p.stdout else ""
        if output:
            print(output.rstrip(), file=log_file, flush=True)
    else:
        # Keep the output in the log while also retaining it for the failure
        # reason. The file is opened in text mode, so seek() with tell()
        # cookies and read from the start of this command to the end.
        log_file.flush()
        start = log_file.tell()
        p = sp.run(argv, cwd=cwd, env=env, stdout=log_file, stderr=sp.STDOUT,
                   timeout=timeout, check=False)
        log_file.flush()
        end = log_file.tell()
        log_file.seek(start)
        output = log_file.read()
        log_file.seek(end)
    if p.returncode:
        message = f"command failed ({p.returncode}): {command}"
        detail = tail_lines(output)
        if detail:
            message += "\n" + detail
        raise Failure(message)
    return p


def child_cpu():
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


class SourceCache:
    """Bare Git object cache; the source under test is always a fresh export."""

    def __init__(self, root, env):
        self.root = root
        self.env = env

    def export(self, name, rev, url, dest, log_file):
        repo = self.root / name
        if not repo.exists():
            run(["git", "init", "--bare", repo], log_file, self.env)
        probe = ["git", "-C", repo, "cat-file", "-e", rev + "^{commit}"]
        if sp.run([str(x) for x in probe], env=self.env, stdout=log_file,
                  stderr=log_file, timeout=60).returncode:
            run(["git", "-C", repo, "fetch", "--no-tags", "--depth=1", url, rev],
                log_file, self.env, timeout=300)
            run(probe, log_file, self.env)
        dest.mkdir(parents=True)
        with sp.Popen(["git", "-C", repo, "archive", rev], env=self.env,
                      stdout=sp.PIPE, stderr=log_file) as p:
            try:
                sp.run(["tar", "-xf", "-", "-C", dest], env=self.env,
                       stdin=p.stdout, stdout=log_file, stderr=log_file,
                       check=True, timeout=300)
            finally:
                p.stdout.close()
            if p.wait():
                raise Failure(f"git archive failed for {name}")


class Compiler:
    def __init__(self, name, argv, origin, version=""):
        self.name = name
        self.argv = [str(x) for x in argv]
        self.origin = origin
        self.version = version


class Cell:
    def __init__(self, corpus, compiler):
        self.corpus = corpus
        self.compiler = compiler
        self.status = "skip"
        self.reason = ""
        self.category = ""
        self.text_bytes = None
        self.binary_bytes = None
        self.compile_cpu = None
        self.compile_wall = None
        self.runtime = None
        self.runtime_cpu = None
        self.output_sha256 = ""

    def as_dict(self):
        return dict(self.__dict__)


def version_of(argv, env):
    try:
        p = sp.run([*argv, "--version"], env=env, stdout=sp.PIPE,
                   stderr=sp.STDOUT, timeout=60, text=True)
    except (OSError, sp.TimeoutExpired):
        return ""
    lines = [l.strip() for l in p.stdout.splitlines() if l.strip()]
    return lines[0] if lines else ""


def build_tcc_from_source(cache, work, host_cc, jobs, env, log_file):
    rev, url = corpus_pins()["tinycc"]
    src = work / "tcc-compiler-src"
    if not (src / "configure").exists():
        cache.export("tinycc", rev, url, src, log_file)
    log(f"tcc package missing; building TinyCC {rev[:12]} with {host_cc}")
    run(["./configure", f"--cc={host_cc}", "--extra-cflags=-O2"],
        log_file, env, cwd=src, timeout=300)
    run(["make", f"-j{jobs}"], log_file, env, cwd=src, timeout=600)
    exe = src / "tcc"
    if not exe.is_file():
        raise Failure("TinyCC build did not produce tcc")
    return exe


def discover_compilers(args, cache, work, env, log_file):
    requested = [c.strip() for c in args.compilers.split(",") if c.strip()]
    run_prefix = shlex.split(args.run_prefix)
    compilers, skipped = [], {}
    for name, override, default in (("gcc", args.cc_gcc, "gcc"),
                                    ("clang", args.cc_clang, "clang"),
                                    ("tcc", args.cc_tcc, "tcc")):
        if name not in requested:
            continue
        argv = shlex.split(override) if override else None
        origin = "configured" if argv else "package"
        if argv is None:
            exe = shutil.which(default)
            if exe:
                argv = [exe]
            elif name == "tcc":
                try:
                    exe = build_tcc_from_source(cache, work, args.link_cc,
                                                args.jobs, env, log_file)
                except (Failure, OSError) as e:
                    skipped[name] = f"no package and source build failed: {e}"
                    continue
                # An uninstalled TinyCC needs -B to find its bundled headers.
                argv = [*run_prefix, str(exe), "-B", str(exe.parent)]
                origin = "source"
        if argv is None:
            skipped[name] = "not found"
            continue
        compilers.append(Compiler(name, argv, origin, version_of(argv, env)))
    if "air" in requested:
        argv = shlex.split(args.cc_air) if args.cc_air else None
        if argv is None:
            exe = shutil.which("aircc")
            argv = [exe] if exe else None
        if argv is None:
            skipped["air"] = "aircc not found"
        else:
            target = [] if args.air_target == "native" else [f"--target={args.air_target}"]
            compilers.append(Compiler("air", [*argv, *target], "configured",
                                      version_of(argv, env)))
    for name, reason in skipped.items():
        log(f"SKIP {name}: {reason}")
    return compilers, skipped


def specification(name, src):
    """Files, flags, link libraries and workloads for one corpus project."""
    if name == "lua":
        files = sorted(p for p in src.glob("*.c") if p.stem not in ("ltests", "onelua"))
        return dict(files=files, flags=["-DLUA_USE_LINUX"], link=["-lm", "-ldl"],
                    workloads=[dict(name="lua", argv=["{exe}", str(FIXTURES / "lua.lua"), "2"])])
    if name == "zlib":
        files = [src / (f + ".c") for f in
                 "adler32 compress crc32 deflate infback inffast inflate inftrees trees uncompr zutil".split()]
        return dict(files=[*files, FIXTURES / "bench.c"], flags=["-DB_ZLIB"],
                    link=["-lm"], workloads=[dict(name="zlib", argv=["{exe}", "2"])])
    if name == "cjson":
        return dict(files=[src / "cJSON.c", FIXTURES / "bench.c"], flags=["-DB_JSON"],
                    link=["-lm"], workloads=[dict(name="json", argv=["{exe}", "2"])])
    if name == "xxhash":
        return dict(files=[src / "xxhash.c", FIXTURES / "bench.c"],
                    flags=["-DB_XXHASH", "-DXXH_VECTOR=0", "-U__SSE2__", "-U__SIZEOF_INT128__"],
                    link=[], workloads=[dict(name="xxhash", argv=["{exe}", "2"])])
    if name == "tinycc":
        return dict(files=[src / "tcc.c"], flags=[], link=["-lm", "-ldl", "-lpthread"],
                    workloads=[dict(name="self-probe",
                                    argv=["{exe}", "-B", "{src}", "-run",
                                          str(FIXTURES / "tcc_probe.c")])])
    raise Failure(f"unknown corpus project {name}")


def prepare_corpus(name, src, args, env, log_file):
    """One-time project configuration shared by every compiler arm."""
    if name == "tinycc":
        # tcc.h includes the config.h that configure generates, and tccpp.c
        # includes the stringified tccdefs_.h. Configure with the target
        # linker driver so the target backend matches the corpus.
        run(["./configure", f"--cc={args.link_cc}"], log_file, env, cwd=src, timeout=300)
        run(["make", f"-j{args.jobs}", "tccdefs_.h"], log_file, env, cwd=src, timeout=300)
        # The workload executes the freshly built tcc with -run, which needs
        # the runtime support archive. Build it with the target C compiler,
        # not with the tcc under test, so every arm shares identical support.
        arch = ""
        for line in (src / "config.mak").read_text().splitlines():
            if line.startswith("ARCH="):
                arch = line.split("=", 1)[1].strip()
        if not arch:
            raise Failure("cannot determine the TinyCC target architecture")
        run(["make", "-C", "lib", f"{arch}-libtcc1-usegcc=yes"],
            log_file, env, cwd=src, timeout=600)


def text_section_bytes(path):
    p = sp.run(["readelf", "-SW", str(path)], stdout=sp.PIPE, stderr=sp.PIPE,
               text=True, check=True)
    total = 0
    for line in p.stdout.splitlines():
        m = re.match(r"\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+([0-9A-Fa-f]+)\s", line)
        if m and (m.group(1) == ".text" or m.group(1).startswith(".text.")):
            total += int(m.group(2), 16)
    return total


def measure_workload(argv, args, env, log_file):
    prefix = shlex.split(args.run_prefix)
    samples, output = [], None
    for _ in range(args.runs):
        before = child_cpu()
        start = time.perf_counter()
        p = sp.run([*prefix, *argv], env=env, stdout=sp.PIPE, stderr=sp.PIPE,
                   timeout=args.timeout)
        elapsed = time.perf_counter() - start
        cpu = child_cpu() - before
        stderr = p.stderr.decode(errors="replace") if p.stderr else ""
        if stderr:
            print(stderr.rstrip(), file=log_file, flush=True)
        if p.returncode:
            detail = tail_lines(stderr)
            if p.returncode < 0:
                number = -p.returncode
                try:
                    name = signal.Signals(number).name
                except ValueError:
                    name = f"signal {number}"
                message = f"workload terminated by {name}: {shlex.join(argv)}"
                kind = "runtime-signal"
            else:
                message = f"workload exited {p.returncode}: {shlex.join(argv)}"
                kind = "runtime-exit"
            if detail:
                message += "\n" + detail
            raise Failure(message, kind=kind)
        if output is None:
            output = p.stdout
        elif p.stdout != output:
            raise Failure(f"workload output is not deterministic: {shlex.join(argv)}",
                          kind="runtime-output")
        samples.append((elapsed, cpu))
    best = min(samples, key=lambda s: s[0])
    return best, output


def build_cell(corpus, spec, src, compiler, args, out, env):
    cell = Cell(corpus, compiler.name)
    work = out / "work" / corpus / compiler.name
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    log_path = out / "logs" / f"{corpus}-{compiler.name}.log"
    before = child_cpu()
    start = time.perf_counter()

    def step(kind, fn, *a, **kw):
        """Run one corpus phase, tagging an unclassified Failure with it."""
        try:
            return fn(*a, **kw)
        except Failure as e:
            if e.kind == "command":
                e.kind = kind
            raise

    try:
        with log_path.open("w+") as log_file:
            objects = []
            for i, source in enumerate(spec["files"]):
                obj = work / f"{i:02d}-{Path(source).stem}.o"
                step("compile-error", run,
                     [*compiler.argv, *COMMON_FLAGS, "-I", src, *spec["flags"],
                      "-c", source, "-o", obj], log_file, env, timeout=args.timeout)
                if not obj.is_file():
                    raise Failure(f"compiler did not produce {obj}", kind="compile-error")
                objects.append(obj)
            exe = work / ("tcc" if corpus == "tinycc" else "program")
            link_argv = (compiler.argv if compiler.name == "tcc"
                         else shlex.split(args.link_cc))
            step("link-error", run,
                 [*link_argv, *objects, *spec["link"], "-o", exe],
                 log_file, env, timeout=args.timeout)
            if not exe.is_file():
                raise Failure(f"linker did not produce {exe}", kind="link-error")
            cell.compile_cpu = child_cpu() - before
            cell.compile_wall = time.perf_counter() - start
            cell.binary_bytes = exe.stat().st_size
            cell.text_bytes = text_section_bytes(exe)
            outputs = []
            for workload in spec["workloads"]:
                argv = [a.replace("{exe}", str(exe)).replace("{src}", str(src))
                        for a in workload["argv"]]
                (cell.runtime, cell.runtime_cpu), output = step(
                    "runtime", measure_workload, argv, args, env, log_file)
                outputs.append(output)
            cell.output_sha256 = hashlib.sha256(b"\0".join(outputs)).hexdigest()
            cell.category = "pass"
            cell.status = "pass"
    except (Failure, OSError, sp.TimeoutExpired) as e:
        cell.status = "fail"
        cell.reason = str(e)
        if isinstance(e, Failure):
            cell.category = e.kind
        elif isinstance(e, sp.TimeoutExpired):
            cell.category = "timeout"
        else:
            cell.category = "toolchain"
        log(f"FAIL {corpus}/{compiler.name} [{cell.category}]: {e}")
    finally:
        if not args.keep_work:
            for obj in work.glob("*.o"):
                obj.unlink()
    return cell


def aggregate(cells, compilers):
    summary = {}
    for comp in compilers:
        mine = [c for c in cells if c.compiler == comp.name]
        summary[comp.name] = dict(
            cells=len(mine),
            passed=sum(c.status == "pass" for c in mine),
            failed=sum(c.status == "fail" for c in mine),
            xfailed=sum(c.status == "xfail" for c in mine),
            text_bytes=sum(c.text_bytes or 0 for c in mine),
            binary_bytes=sum(c.binary_bytes or 0 for c in mine),
            compile_cpu=round(sum(c.compile_cpu or 0 for c in mine), 3),
            runtime=round(sum(c.runtime or 0 for c in mine), 3),
        )
    return summary


def write_receipt(receipt, out):
    (out / "receipt.json").write_text(json.dumps(receipt, indent=2) + "\n")
    lines = [
        "# AArch64 compiler corpus receipt",
        "",
        f"- result: **{receipt['result']}**",
        f"- host: `{receipt['host']['machine']}` ({receipt['host']['system']})",
        f"- generated: {receipt['generated_at']}",
        "",
        "| corpus | compiler | status | category | .text | binary | compile CPU (s) | runtime (s) | note |",
        "| --- | --- | --- | --- | ---: | ---: | ---: | ---: | --- |",
    ]
    for c in receipt["cells"]:
        def num(v):
            return "-" if v is None else (f"{v}" if isinstance(v, int) else f"{v:.3f}")
        note = (c["reason"] or "").replace("|", "\\|").replace("\n", " ")
        lines.append(
            f"| {c['corpus']} | {c['compiler']} | {c['status']} | {c['category']} "
            f"| {num(c['text_bytes'])} | {num(c['binary_bytes'])} "
            f"| {num(c['compile_cpu'])} | {num(c['runtime'])} | {note} |")
    lines += ["", "| compiler | cells | passed | failed | xfailed | .text | binary | compile CPU (s) | runtime (s) |",
              "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"]
    for name, s in receipt["summary"].items():
        lines.append(f"| {name} | {s['cells']} | {s['passed']} | {s['failed']} | {s['xfailed']} "
                     f"| {s['text_bytes']} | {s['binary_bytes']} | {s['compile_cpu']} | {s['runtime']} |")
    (out / "receipt.md").write_text("\n".join(lines) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--source-cache", type=Path,
                        default=Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache"))
                        / "air-arm64-corpus")
    parser.add_argument("--compilers", default="gcc,clang,tcc,air")
    parser.add_argument("--corpora", default="",
                        help="comma separated corpus projects to build (default: all)")
    parser.add_argument("--xfail", default="",
                        help="comma separated corpus:compiler cells whose failure is a known limitation")
    parser.add_argument("--required", default="",
                        help="comma separated compiler arms that must be available")
    parser.add_argument("--cc-gcc", help="command for the GCC arm (default: gcc)")
    parser.add_argument("--cc-clang", help="command for the Clang arm (default: clang)")
    parser.add_argument("--cc-tcc", help="command for the TinyCC arm (default: tcc)")
    parser.add_argument("--cc-air", help="command for the AIR arm (default: aircc)")
    parser.add_argument("--air-target", default="aarch64-linux-gnu",
                        help="--target passed to AIRcc, or 'native' (default: aarch64-linux-gnu)")
    parser.add_argument("--link-cc", default="gcc",
                        help="linker driver for corpus objects (default: gcc)")
    parser.add_argument("--run-prefix", default="",
                        help="prefix for produced programs, e.g. 'qemu-aarch64 -L /usr/aarch64-linux-gnu'")
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--timeout", type=int, default=600)
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    parser.add_argument("--allow-foreign-host", action="store_true",
                        help="do not require an AArch64 host (cross validation only)")
    parser.add_argument("--keep-work", action="store_true")
    args = parser.parse_args()
    if args.runs < 1 or args.jobs < 1:
        parser.error("--runs and --jobs must be >= 1")
    machine = platform.machine().lower()
    if machine not in ARM_HOSTS and not args.allow_foreign_host:
        parser.error(f"expected an AArch64 host (got {machine}); pass --allow-foreign-host for cross validation")

    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    for stale in ("work", "logs"):
        if (out / stale).exists():
            shutil.rmtree(out / stale)
    (out / "logs").mkdir()
    env = build_env()
    pins = corpus_pins()
    log_file = (out / "logs" / "driver.log").open("w+")

    def driver(message):
        print(message, file=log_file, flush=True)
        log(message)

    try:
        driver(f"host {machine}; AIR target {args.air_target}; corpus {', '.join(pins)}")
        compilers, skipped = discover_compilers(
            args, SourceCache(args.source_cache, env), out / "work", env, log_file)
        if not compilers:
            receipt = dict(
                result="skipped", reason="no compiler arms available",
                generated_at=time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                host=dict(machine=platform.machine(), system=platform.platform(),
                          python=platform.python_version()),
                cells=[], summary={}, compilers={}, skipped_compilers=skipped)
            write_receipt(receipt, out)
            driver("SKIP: no compiler arms available")
            return 0
        missing_required = [n for n in args.required.split(",")
                            if n and n not in {c.name for c in compilers}]
        wanted = {n for n in args.corpora.split(",") if n} or set(pins)
        unknown = sorted(wanted - set(pins))
        if unknown:
            parser.error(f"unknown corpus project(s): {', '.join(unknown)}")
        cells = []
        for name, (rev, url) in pins.items():
            if name not in wanted:
                continue
            src = out / "work" / "src" / name
            driver(f"== {name} {rev[:12]}")
            try:
                SourceCache(args.source_cache, env).export(name, rev, url, src, log_file)
            except (Failure, OSError, sp.TimeoutExpired) as e:
                for comp in compilers:
                    cell = Cell(name, comp.name)
                    cell.status, cell.reason = "fail", f"source export failed: {e}"
                    cell.category = "source-export"
                    cells.append(cell)
                continue
            spec = specification(name, src)
            try:
                prepare_corpus(name, src, args, env, log_file)
            except (Failure, OSError, sp.TimeoutExpired) as e:
                for comp in compilers:
                    cell = Cell(name, comp.name)
                    cell.status, cell.reason = "fail", f"corpus preparation failed: {e}"
                    cell.category = "preparation"
                    cells.append(cell)
                continue
            for comp in compilers:
                driver(f"-- {name} / {comp.name} ({comp.origin})")
                cells.append(build_cell(name, spec, src, comp, args, out, env))

        # Output equality is checked against GCC when it ran, else the first pass.
        by_corpus = {}
        for cell in cells:
            if cell.status == "pass":
                by_corpus.setdefault(cell.corpus, []).append(cell)
        for corpus, group in by_corpus.items():
            ref = next((c for c in group if c.compiler == "gcc"), group[0])
            for cell in group:
                if cell.output_sha256 != ref.output_sha256:
                    cell.status = "fail"
                    cell.category = "output-mismatch"
                    cell.reason = f"output differs from {ref.compiler}"
                    driver(f"MISMATCH {corpus}/{cell.compiler} vs {ref.compiler}")

        failed = [c for c in cells if c.status == "fail"]
        passed = [c for c in cells if c.status == "pass"]
        xfail = {tuple(x.split(":", 1)) for x in args.xfail.split(",") if x}
        for cell in cells:
            if cell.status == "fail" and (cell.corpus, cell.compiler) in xfail:
                cell.status = "xfail"
                cell.reason = "known limitation: " + cell.reason
                driver(f"XFAIL {cell.corpus}/{cell.compiler} [{cell.category}]: {cell.reason}")
        failed = [c for c in cells if c.status == "fail"]
        passed = [c for c in cells if c.status == "pass"]
        known = [c for c in cells if c.status == "xfail"]
        if missing_required:
            result = "failed"
            driver(f"missing required compiler arm(s): {', '.join(missing_required)}")
        elif failed:
            result = "failed"
        elif not passed:
            result = "skipped"
        else:
            result = "passed"
        receipt = dict(
            result=result,
            generated_at=time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            host=dict(machine=platform.machine(), system=platform.platform(),
                      python=platform.python_version()),
            options=dict(air_target=args.air_target, run_prefix=args.run_prefix,
                         link_cc=args.link_cc, runs=args.runs,
                         compilers=args.compilers, corpora=args.corpora,
                         xfail=args.xfail, required=args.required),
            compilers={c.name: dict(argv=c.argv, origin=c.origin, version=c.version)
                       for c in compilers},
            skipped_compilers=skipped,
            missing_required=missing_required,
            corpus={n: dict(revision=r, url=u) for n, (r, u) in pins.items() if n in wanted},
            cells=[c.as_dict() for c in cells],
            summary=aggregate(cells, compilers),
        )
        write_receipt(receipt, out)
        driver(f"RESULT {result}: {len(passed)} passed, {len(failed)} failed, "
               f"{len(known)} known failures, "
               f"{len(cells) - len(passed) - len(failed) - len(known)} skipped")
        for cell in failed:
            driver(f"  FAIL {cell.corpus}/{cell.compiler} [{cell.category}]: {cell.reason}")
        if not args.keep_work:
            shutil.rmtree(out / "work", ignore_errors=True)
        return 0 if result in ("passed", "skipped") else 1
    finally:
        log_file.close()


if __name__ == "__main__":
    sys.exit(main())
