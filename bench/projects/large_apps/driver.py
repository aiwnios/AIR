#!/usr/bin/env python3
"""Opt-in, offline-after-prepare native Git, Valkey and CPython benchmarks (Linux)."""
import argparse
import hashlib
import json
import os
import platform
import resource
import re
import shutil
import signal
import subprocess
import sys
import tarfile
import time
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
PINS = json.loads((HERE / "sources.json").read_text())
BIN = {"git": "git", "valkey": "src/valkey-server", "cpython": "python"}
GENERATED = {"git": ["GIT-BUILD-OPTIONS", "GIT-VERSION-FILE", "command-list.h", "config-list.h"],
             "valkey": ["src/release.h", "src/.make-settings"],
             "cpython": ["Makefile", "pyconfig.h", "Modules/config.c"]}


def digest(p):
    with open(p, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def write(p, data):
    tmp = p.with_suffix(".tmp")
    tmp.write_text(json.dumps(data, indent=2, allow_nan=False) + "\n")
    tmp.replace(p)


def outside(path):
    path = path.resolve()
    repo = HERE.parents[2]
    if path == repo or repo in path.parents:
        raise ValueError(f"{path}: keep data and outputs outside AIR")
    return path


def archive_path(root, app):
    # CPython has a rolling release pin; preserve older comparison inputs.
    return root / (f"cpython-{PINS[app]['tag']}.tar.gz" if app == "cpython" else app + ".tar.gz")


def pin_archive(root, app):
    f = archive_path(root, app)
    if not f.is_file() or digest(f) != PINS[app]["tar_sha256"]:
        raise ValueError(f"missing/mismatched pinned archive {f}; use prepare")
    return f


def prepare_support(root):
    for name,pin in json.loads((HERE/"support.json").read_text()).items():
        file=root/name
        if not file.exists():
            tmp=root/(name+".part")
            with urllib.request.urlopen(pin["url"],timeout=90) as src, tmp.open("xb") as dst:
                shutil.copyfileobj(src,dst)
            if digest(tmp)!=pin["sha256"]: raise ValueError(f"{name}: support hash mismatch")
            tmp.rename(file)
        if digest(file)!=pin["sha256"]: raise ValueError(f"{name}: support hash mismatch")


def prepare(root, apps):
    root.mkdir(exist_ok=True, parents=True)
    for app in apps:
        f = archive_path(root, app)
        if not f.exists():
            pin = PINS[app]
            tmp = f.with_suffix(".part")
            with urllib.request.urlopen(f"https://codeload.github.com/{pin['project']}/tar.gz/{pin['commit']}", timeout=90) as src, tmp.open("xb") as dst:
                shutil.copyfileobj(src, dst)
            if digest(tmp) != pin["tar_sha256"]:
                raise ValueError(f"upstream archive SHA mismatch; will not unpack {tmp}")
            tmp.rename(f)
        pin_archive(root, app)
        if app=="cpython": prepare_support(root)
        print(f"{app} {PINS[app]['tag']} {PINS[app]['commit']}", flush=True)


def measure(cmd, cwd, env, log, timeout):
    with open(log, "wb") as stream:
        r = resource.getrusage(resource.RUSAGE_CHILDREN)
        start = time.perf_counter()
        proc = subprocess.Popen(cmd, cwd=cwd, env=env, stdout=stream, stderr=subprocess.STDOUT, start_new_session=True)
        try:
            code = proc.wait(timeout)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()
            code = 124
        s = resource.getrusage(resource.RUSAGE_CHILDREN)
    return dict(command=cmd, cwd=str(cwd), log=str(log), rc=code, wall_s=time.perf_counter()-start,
                child_user_s=s.ru_utime-r.ru_utime, child_sys_s=s.ru_stime-r.ru_stime)


def wrapper(out, cc):
    # A wrapper records actual compiler subprocesses, not configure's idea of the tool.
    w = out / "cc-log"
    w.write_text(f"#!{sys.executable}\n" + """import os,subprocess,sys,time,json\nfrom pathlib import Path\n""" +
        f"cc={str(cc)!r}\nlog={str(out/'compiler.jsonl')!r}\n" + """
start=time.perf_counter()
p=subprocess.Popen([cc,*sys.argv[1:]])
_, status, r=os.wait4(p.pid,0)
p.returncode=os.waitstatus_to_exitcode(status)
row=dict(argv=sys.argv[1:],cwd=os.getcwd(),rc=p.returncode,wall_s=time.perf_counter()-start,
         user_s=r.ru_utime,sys_s=r.ru_stime,rss_kib=r.ru_maxrss)
fd=os.open(log,os.O_WRONLY|os.O_APPEND|os.O_CREAT,0o600)
os.write(fd,(json.dumps(row)+'\\n').encode()); os.close(fd)
raise SystemExit(p.returncode if p.returncode>=0 else 128-p.returncode)
""")
    w.chmod(0o755)
    return str(w)


CPYTHON_MODES = {"default": (), "computed-goto": ("--with-computed-gotos",),
                 "switch": ("--without-computed-gotos",), "tail": ("--with-tail-call-interp",)}

def cpython_mode_evidence(src, requested):
    """Use the configured ABI and actual object symbols, not an indirect jump heuristic."""
    header=(src/"pyconfig.h").read_text()
    def define(name):
        m=re.search(r"^#define\s+"+name+r"\s+([01])\s*$",header,re.M)
        return int(m.group(1)) if m else None
    have,use,tail=(define(k) for k in ("HAVE_COMPUTED_GOTOS","USE_COMPUTED_GOTOS","_Py_TAIL_CALL_INTERP"))
    effective="tail" if tail else "computed-goto" if (have if use is None else use) else "switch"
    output=subprocess.check_output(["nm","--defined-only",str(src/"Python/ceval.o")],text=True)
    handlers={m.group(1) for m in re.finditer(r"^[0-9a-fA-F]+\s+[tT]\s+(_TAIL_CALL_[^.\s]+)$",output,re.M)}
    if (requested!="default" and requested!=effective) or (effective=="tail" and len(handlers)<2) or (effective!="tail" and handlers):
        raise ValueError(f"CPython interpreter mismatch: requested={requested}, config={effective}, handlers={len(handlers)}")
    if effective=="computed-goto" and not have:
        raise ValueError("the configured compiler did not pass the computed-goto feature check")
    return {"requested":requested,"effective":effective,"HAVE_COMPUTED_GOTOS":have,
            "USE_COMPUTED_GOTOS":use,"_Py_TAIL_CALL_INTERP":tail,"tail_handler_symbols":len(handlers)}

def cpython_arm_mode(receipt):
    info=receipt.get("cpython_interpreter",{})
    if "effective" in info:return info["effective"]
    # Original receipts did not record a mode. Historical standard recipes
    # used the default computed-goto build on the supported Linux hosts.
    # Honor an explicitly recorded configure flag in an older custom recipe.
    for stage in receipt.get("stages",[]):
        cmd=stage.get("command",[])
        if "--with-tail-call-interp" in cmd:return "tail"
        if "--without-computed-gotos" in cmd:return "switch"
    return "computed-goto"

def validate_cpython_modes(arms, allow):
    if next(iter(arms.values()))["app"]!="cpython":
        if allow:raise ValueError("--allow-cpython-mode-mismatch applies only to CPython")
        return {}
    modes={label:cpython_arm_mode(receipt) for label,receipt in arms.items()}
    if len(set(modes.values()))>1 and not allow:
        raise ValueError(f"mismatched CPython interpreter modes {modes}; use --allow-cpython-mode-mismatch for an explicit mode experiment")
    return modes

def recipes(app, cc, opt, jobs, cpython_interpreter="default"):
    flag = "-" + opt
    if app == "git":
        return [["make", f"-j{jobs}", "V=1", "NO_CURL=YesPlease", "NO_EXPAT=YesPlease",
                 "NO_GETTEXT=YesPlease", "NO_TCLTK=YesPlease", "NO_PERL=YesPlease", "NO_PYTHON=YesPlease",
                 "NO_OPENSSL=YesPlease", "NO_ICONV=YesPlease", f"CC={cc}", f"CFLAGS={flag}", "all", "t/helper/test-tool", "GIT-BUILD-OPTIONS"]]
    if app == "valkey":
        # The top-level .DEFAULT rule invokes a separate recursive make for
        # each target. Enter src once so both goals share one dependency DAG.
        return [["make", "-C", "src", f"-j{jobs}", "V=1", "MALLOC=libc", "BUILD_TLS=no", "USE_SYSTEMD=no",
                 "BUILD_WITH_MODULES=no", f"CC={cc}", f"OPT={flag}", f"OPTIMIZATION={flag}", f"CFLAGS={flag}", "valkey-server", "valkey-benchmark"]]
    return [["./configure", "--without-ensurepip", "--disable-test-modules", *CPYTHON_MODES[cpython_interpreter]], ["make", f"-j{jobs}", "all"]]


def native_artifacts(src):
    # Ensure no binary objects from an upstream distribution were accidentally linked.
    return sorted(str(p.relative_to(src)) for ext in ("*.o","*.a","*.so") for p in src.rglob(ext))


def app_build(a):
    if a.cpython_interpreter!="default" and a.app!="cpython":
        raise ValueError("--cpython-interpreter applies only to CPython")
    cache = outside(a.cache)
    out = outside(a.out)
    if any(c not in "/-_.abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789" for c in str(out)):
        raise ValueError("use a shell/make-safe output path without spaces")
    arch = pin_archive(cache, a.app)
    cc_found = shutil.which(a.cc)
    if not cc_found:
        raise ValueError(f"compiler not found: {a.cc}")
    cc = Path(cc_found).absolute()
    out.mkdir(parents=True, exist_ok=False)
    with tarfile.open(arch) as ar:
        ar.extractall(out / "unpacked", filter="data")
    roots = list((out / "unpacked").iterdir())
    if len(roots) != 1 or not roots[0].is_dir():
        raise ValueError("unexpected archive layout")
    src = roots[0]
    debris = native_artifacts(src)
    if debris:
        raise ValueError(f"archive includes build artifacts: {debris}")
    w = wrapper(out, cc)
    home = out / "home"
    home.mkdir()
    env = {"HOME": str(home), "PATH": os.environ["PATH"], "LC_ALL":"C", "TZ":"UTC",
           "CC":w, "CFLAGS":"-"+a.opt, "SOURCE_DATE_EPOCH":"1700000000", "PYTHONHASHSEED":"0",
           "GIT_CONFIG_NOSYSTEM":"1", "GIT_CONFIG_GLOBAL":"/dev/null", "CONFIG_SITE":"/dev/null"}
    if a.openssl_pkg_config_path is not None:
        if a.app != "cpython":
            raise ValueError("--openssl-pkg-config-path applies only to CPython")
        pc = a.openssl_pkg_config_path.resolve(strict=True)
        if not (pc / "openssl.pc").is_file():
            raise ValueError("OpenSSL pkg-config directory must contain openssl.pc")
        env["PKG_CONFIG_PATH"] = str(pc)
    report = dict(app=a.app, label=a.label, pin=PINS[a.app], opt=a.opt, jobs=a.jobs, src=str(src),
                  compiler=str(cc), compiler_sha256=digest(cc),
                  version=subprocess.check_output([cc, "--version"], text=True).splitlines()[0],
                  platform=platform.platform(), driver_sha256=digest(__file__), env=env, stages=[], status="building")
    if a.app=="cpython":report["cpython_interpreter"]={"requested":a.cpython_interpreter}
    receipt = out / "build.json"
    write(receipt,report)
    for i, cmd in enumerate(recipes(a.app,w,a.opt,a.jobs,a.cpython_interpreter)):
        rec=measure(cmd,src,env,out/f"stage-{i}.log",a.timeout)
        report["stages"].append(rec)
        write(receipt,report)
        if rec["rc"]: break
    records=[json.loads(line) for line in (out/"compiler.jsonl").read_text().splitlines()] if (out/"compiler.jsonl").exists() else []
    compiled=[r for r in records if r["rc"] == 0 and "-c" in r["argv"] and any(x.endswith(".c") for x in r["argv"])]
    report.update(compiler_calls=len(records),compile_c_calls=len(compiled),compile_child_cpu_s=sum(r["user_s"]+r["sys_s"] for r in compiled),
                  compile_child_wall_sum_s=sum(r["wall_s"] for r in compiled),peak_compiler_kib=max((r["rss_kib"] for r in records),default=None),
                  generated={p:digest(src/p) for p in GENERATED[a.app] if (src/p).is_file()})
    binary=src/BIN[a.app]
    ok=all(r["rc"]==0 for r in report["stages"]) and binary.is_file() and bool(compiled)
    if ok and a.app=="cpython":
        try:report["cpython_interpreter"]=cpython_mode_evidence(src,a.cpython_interpreter)
        except (OSError,ValueError,subprocess.CalledProcessError) as e:
            report["mode_error"]=str(e);ok=False
    if ok:
        size = subprocess.run(["size","-A",str(binary)],capture_output=True,check=True,text=True)
        text=sum(int(c[1]) for ln in size.stdout.splitlines() if len(c:=ln.split())>=3 and c[0].startswith(".text"))
        report.update(binary=str(binary),binary_sha256=digest(binary),binary_bytes=binary.stat().st_size,text_bytes=text)
    report["status"]="ok" if ok else "build_failed"
    write(receipt,report)
    print(f"{a.app}: {report['status']}; {len(compiled)} C compilation actions. {receipt}",flush=True)
    return 0 if ok else 1


def positive(s):
    n=int(s)
    if n<1: raise argparse.ArgumentTypeError("must be >= 1")
    return n


def main():
    p=argparse.ArgumentParser(description=__doc__)
    sp=p.add_subparsers(dest="action",required=True)
    q=sp.add_parser("prepare",help="only networked step; verify or fetch exact tarballs")
    q.add_argument("--cache",required=True,type=Path);q.add_argument("--app",choices=PINS,action="append")
    q=sp.add_parser("build",help="fresh pinned source build, no fallback compiler")
    q.add_argument("--cache",required=True,type=Path);q.add_argument("--out",required=True,type=Path)
    q.add_argument("--app",choices=PINS,required=True);q.add_argument("--cc",required=True)
    q.add_argument("--label",required=True);q.add_argument("--opt",choices=["O0","O1","O2","O3"],default="O2")
    q.add_argument("--openssl-pkg-config-path",type=Path,help="CPython: explicit compatible OpenSSL pkg-config directory")
    q.add_argument("--cpython-interpreter",choices=tuple(CPYTHON_MODES),default="default",
                   help="CPython configure mode; default preserves the upstream recipe")
    q.add_argument("--jobs",type=positive,default=1);q.add_argument("--timeout",type=positive,default=3600,help="seconds per build stage")
    q=sp.add_parser("upstream",help="recommended: actual project-provided benchmarks")
    q.add_argument("--allow-cpython-mode-mismatch",action="store_true",help="allow an explicitly labeled cross-mode CPython experiment")
    q.add_argument("--reference",type=Path,required=True);q.add_argument("--candidate",type=Path)
    q.add_argument("--out",type=Path,required=True);q.add_argument("--cache",type=Path,required=True)
    q.add_argument("--rounds",type=positive,default=3);q.add_argument("--scale",choices=["smoke","full"],default="smoke")
    q.add_argument("--cpu",type=int)
    q.add_argument("--valkey-pipeline",type=positive,default=1,
                   help="requests per batch for valkey-benchmark (must divide the request count)")
    q=sp.add_parser("run",help="supplementary custom correctness workloads and A/A/B rounds")
    q.add_argument("--allow-cpython-mode-mismatch",action="store_true",help="allow an explicitly labeled cross-mode CPython experiment")
    q.add_argument("--reference",type=Path,required=True);q.add_argument("--candidate",type=Path)
    q.add_argument("--out",type=Path,required=True);q.add_argument("--rounds",type=positive,default=3)
    q.add_argument("--scale",choices=["smoke","full"],default="smoke");q.add_argument("--cpu",type=int)
    args=p.parse_args()
    if args.action=="prepare": prepare(outside(args.cache),args.app or list(PINS))
    elif args.action=="build": return app_build(args)
    elif args.action=="upstream":
        from upstream import official
        return official(args)
    else:
        from workloads import compare
        return compare(args)
    return 0


if __name__=="__main__":
    sys.exit(main())
