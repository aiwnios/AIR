#!/usr/bin/env python3
"""Opt-in native Linux headless LMDB, PCRE2-8 (no JIT) and libxml2 workloads."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import shlex
import shutil
import signal
import statistics
import subprocess as sp
import sys
import tempfile
import threading
import time

import upstream

HERE = Path(__file__).resolve().parent
AIR = HERE.parents[2]
PINS = {n: (tag, sha, url) for n, tag, sha, url in
        (line.split("\t") for line in (HERE/"SOURCES.tsv").read_text().splitlines())}
FULL = {"lmdb": 262144, "pcre2": 262144, "libxml2": 131072}
PHASES = {"lmdb": {"insert_commit", "lookup", "scan"}, "pcre2": {"compile", "match"},
          "libxml2": {"dom_parse", "xpath", "dom_free", "sax"}}


def digest(path):
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def git(src, *argv):
    return sp.check_output(["git", "-C", src, *argv], text=True).strip()


def pin(root, name, prepare):
    tag, sha, url = PINS[name]
    src = root/name
    if not src.exists() and prepare:
        root.mkdir(parents=True, exist_ok=True)
        sp.run(["git", "init", "-q", src], check=True)
        git(src, "remote", "add", "origin", url)
        git(src, "fetch", "--depth=1", "origin", "tag", tag)
        if git(src, "rev-parse", "FETCH_HEAD^{commit}") != sha:
            raise ValueError(f"{name}: release tag no longer matches pinned commit")
        git(src, "checkout", "-q", "--detach", sha)
    if not (src/".git").exists() or git(src, "rev-parse", "HEAD") != sha:
        raise ValueError(f"{name}: missing or wrong pinned checkout; see --prepare")
    if git(src, "status", "--porcelain", "--untracked-files=all", "--ignored"):
        raise ValueError(f"{name}: checkout contains modifications or extra files")
    return src


def executable(name):
    exe = shutil.which(name)
    if not exe:
        raise ValueError(f"executable not found: {name}")
    return str(Path(exe).absolute())


def checked(argv, log, cwd=None):
    cmd = list(map(str, argv))
    with log.open("w") as f:
        print("+ " + shlex.join(cmd), file=f, flush=True)
        sp.run(cmd, stdout=f, stderr=sp.STDOUT, cwd=cwd, check=True)


def config(src, dest, name, gcc):
    if name == "lmdb":
        base = src/"libraries/liblmdb"
        return [(base/x, ["-pthread", "-I"+str(base)]) for x in ("mdb.c","midl.c")], ["-I"+str(base)]
    cm = ["cmake", "-S", src, "-B", dest, "-G", "Ninja", "-DCMAKE_C_COMPILER="+gcc,
          "-DCMAKE_POLICY_VERSION_MINIMUM=3.5", "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
          "-DCMAKE_BUILD_TYPE=Release", "-DBUILD_SHARED_LIBS=OFF"]
    if name == "pcre2":
        cm += ["-DBUILD_STATIC_LIBS=ON","-DPCRE2_BUILD_PCRE2_8=ON","-DPCRE2_BUILD_PCRE2_16=OFF",
               "-DPCRE2_BUILD_PCRE2_32=OFF","-DPCRE2_SUPPORT_JIT=OFF","-DPCRE2_BUILD_TESTS=OFF",
               "-DPCRE2_BUILD_PCRE2GREP=OFF","-DPCRE2_REBUILD_CHARTABLES=OFF"]
        target = "pcre2-8-static"
        headers = ["-DPCRE2_STATIC","-I"+str(dest)]
    else:
        cm += ["-DLIBXML2_WITH_"+x+"=OFF" for x in ("PROGRAMS","TESTS","PYTHON","ZLIB","LZMA",
                                                         "ICONV","ICU","MODULES","HTTP","FTP")]
        target = "LibXml2"
        headers = ["-DLIBXML_STATIC","-I"+str(dest),"-I"+str(src/"include")]
    checked(cm, dest.parent/"configure.log")
    commands = json.loads((dest/"compile_commands.json").read_text())
    plan = []
    for c in commands:
        argv = c.get("arguments") or shlex.split(c["command"])
        if not any("CMakeFiles/"+target+".dir/" in x for x in argv):
            continue
        file = Path(c["file"])
        if file.suffix != ".c" or not file.is_file():
            raise ValueError("unexpected source type/path: "+str(file))
        # Recover per-TU configuration, not host-specific optimizer/warning choices.
        flags = []
        i = 1
        while i < len(argv):
            a = argv[i]
            if a in ("-D", "-U", "-I", "-isystem", "-iquote", "-include"):
                flags.extend([a, argv[i+1]]); i += 2; continue
            if a.startswith(("-D", "-U", "-I", "-isystem", "-iquote")) or a == "-pthread":
                flags.append(a)
            i += 1
        plan.append((file, flags))
    if not plan or len({p for p, _ in plan}) != len(plan):
        raise ValueError("empty/duplicate CMake target C source list: "+target)
    if name=="pcre2" and not any(p.name=="pcre2_chartables.c" for p,_ in plan):
        raise ValueError("PCRE2 generated chartables missing")
    return sorted(plan), headers


def compile_one(cmd, log, timeout):
    cmd = list(map(str,cmd)); start = time.monotonic(); timed_out = []
    with log.open("wb") as stream:
        proc = sp.Popen(cmd, stdout=stream, stderr=sp.STDOUT, start_new_session=True)
        def expire():
            try:
                os.killpg(proc.pid, signal.SIGKILL); timed_out.append(True)
            except ProcessLookupError:
                pass
        timer = threading.Timer(timeout, expire); timer.start()
        try:
            _, status, usage = os.wait4(proc.pid, 0)
            proc.returncode = os.waitstatus_to_exitcode(status)
        finally:
            timer.cancel(); timer.join()
    return dict(command=cmd, rc=proc.returncode, timeout=bool(timed_out), wall=time.monotonic()-start,
                cpu=usage.ru_utime+usage.ru_stime, peak_rss_kib=usage.ru_maxrss, log=str(log))


def one_build(cc, key, src, dest, plan, args, host, name, gcc):
    b = dict(key=key, compiler=cc, binary_sha256=digest(cc),
             version=sp.check_output([cc,"--version"],text=True).splitlines()[0], tus=[])
    dest.mkdir()
    objs = []
    for i,(source, flags) in enumerate(plan):
        obj = dest/f"{i:02}-{source.stem}.o"
        cmd = [cc,"-std=gnu17","-"+args.opt,"-DNDEBUG","-ffp-contract=off",*flags,"-c",source,"-o",obj]
        row=compile_one(cmd,obj.with_suffix(".log"),args.timeout)
        row.update(source=str(source),source_sha256=digest(source))
        if row["rc"] == 0:
            row["object_sha256"]=digest(obj); objs.append(obj)
        b["tus"].append(row)
    b["compile_wall_s"] = sum(row["wall"] for row in b["tus"])
    b["compile_cpu_s"] = sum(row["cpu"] for row in b["tus"])
    b["peak_tu_rss_kib"] = max(row["peak_rss_kib"] for row in b["tus"])
    b["objects_built"]=len(objs)
    b["all_objects"]=len(plan)==len(objs)
    b["ready"]=False
    if not b["all_objects"]:
        return b
    b["text_bytes"]=sum(int(c[1]) for line in sp.check_output(["size","-A",*objs],text=True).splitlines()
                       if len(c:=line.strip().split())>=3 and c[0].startswith(".text"))
    ar=dest/"libtested.a"; checked(["ar","rcs",ar,*objs],dest/"archive.log")
    link=[gcc,host,ar,"-pthread","-lm","-ldl","-o",dest/"bench"]
    b["link"]=compile_one(link,dest/"link.log",args.timeout)
    b["ready"]=b["link"]["rc"]==0
    if b["ready"]:
        b["executable_sha256"]=digest(dest/"bench")
    return b


def invoke(binary, n, temp_root, timeout, expected, name):
    with tempfile.TemporaryDirectory(prefix="data-",dir=temp_root) as tmp:
        cmd=[str(binary),str(n),tmp]
        try:
            r=sp.run(cmd, text=True, capture_output=True, timeout=timeout)
        except sp.TimeoutExpired:
            return dict(command=cmd,rc=None,valid=False,timeout=True)
    observed=r.stdout.strip(); metrics={}
    for line in r.stderr.splitlines():
        p=line.split()
        if len(p)==5 and p[0]=="METRIC":
            metrics[p[1]]=dict(wall=float(p[2]),cpu=float(p[3]),peak_rss_kib=int(p[4]))
    ok=r.returncode==0 and set(metrics)==PHASES[name] and observed.startswith(name+" n="+str(n)+" ")
    return dict(command=cmd,rc=r.returncode,valid=ok and (expected is None or observed==expected),
                stdout=observed,stderr=r.stderr.strip(),phases=metrics)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--source-root",required=True,type=Path)
    p.add_argument("--project",action="append",choices=PINS,help="repeat; default: all three")
    p.add_argument("--prepare",action="store_true",help="fetch exact upstream pins, verify pristine, exit")
    p.add_argument("--build-only",action="store_true",help="build without starting any workload or timing")
    p.add_argument("--upstream-tools",action="store_true",help="build official project drivers with each library compiler; print commands for later")
    p.add_argument("--out",type=Path,help="fresh external directory for logs/results; required for a run")
    p.add_argument("--cc",action="append",default=[],help="extra compiler for ALL library C files; repeat")
    p.add_argument("--gcc",default="gcc",help="reference engine compiler, fixed harness compiler and final linker")
    p.add_argument("--opt",choices=("O2","O3"),default="O2")
    p.add_argument("--size",choices=("smoke","full"),default="smoke")
    p.add_argument("--count",type=int,help="override per-library data size (power of two, 512 to 1048576)")
    p.add_argument("--rounds",type=int,default=3)
    p.add_argument("--timeout",type=int,default=300,help="per-TU, link, and harness timeout, seconds")
    p.add_argument("--cpu",type=int,help="one allowed logical CPU (default: first)")
    a=p.parse_args()
    root=a.source_root.resolve(); names=list(dict.fromkeys(a.project or PINS))
    if root==AIR or AIR in root.parents:
        p.error("source root must be outside AIR")
    srcs={n:pin(root,n,a.prepare) for n in names}
    if a.prepare:
        for n in names:print(n,*PINS[n],sep="\t")
        return 0
    if a.out is None:p.error("provide --out")
    out=a.out.resolve()
    if out.exists() or out==AIR or AIR in out.parents or out==root or root in out.parents:
        p.error("output must be a NEW directory outside AIR and the source root")
    if sys.platform!="linux" or not hasattr(os,"sched_getaffinity"):
        p.error("Linux is currently required (affinity, wait4 KiB, process groups)")
    cpu=min(os.sched_getaffinity(0)) if a.cpu is None else a.cpu
    if cpu not in os.sched_getaffinity(0):p.error("CPU is not in this process's affinity mask")
    if a.count is not None and not (512<=a.count<=1048576 and a.count&(a.count-1)==0):
        p.error("--count must be a power of two from 512 to 1048576")
    if a.rounds<1 or a.timeout<1:p.error("rounds and timeout must be positive")
    gcc=executable(a.gcc);compilers=[gcc,*map(executable,a.cc)]
    if len(set(compilers))!=len(compilers):p.error("duplicate compiler (GCC is included)")
    os.sched_setaffinity(0,{cpu});out.mkdir(parents=True);os.environ["LC_ALL"]="C"
    report=dict(platform=platform.platform(),cpu=cpu,opt=a.opt,size=a.size,
                harness_header_sha256=digest(HERE/"common.h"), results={})
    result=out/"results.json"
    def save():result.write_text(json.dumps(report,indent=2)+"\n")
    failed=False; rng=random.Random(9681777)
    for name in names:
        parent=out/name;parent.mkdir();src=srcs[name]
        r=report["results"][name]=dict(tag=PINS[name][0],commit=PINS[name][1],url=PINS[name][2],
                                     builds=[],runs=[],summary=[])
        try:
            plan,headers=config(src,parent/"config",name,gcc)
            r["total_tus"]=len(plan);host=parent/"harness.o";case=HERE/(name+"_case.c")
            hcmd=[gcc,"-std=gnu17","-O2","-DNDEBUG","-ffp-contract=off",*headers,"-c",case,"-o",host]
            checked(hcmd,parent/"harness.log")
            r.update(harness_command=list(map(str,hcmd)),harness_source_sha256=digest(case),harness_object_sha256=digest(host))
        except (ValueError,sp.CalledProcessError) as e:
            r["configuration_error"]=str(e);failed=True;save();continue
        bins={}
        for i,cc in enumerate(compilers):
            key=f"{i}-{Path(cc).name}"; dest=parent/key
            b=one_build(cc,key,src,dest,plan,a,host,name,gcc);r["builds"].append(b)
            print(f"{name} {key}: {b['objects_built']}/{len(plan)} C TUs; executable {'yes' if b['ready'] else 'no'}",flush=True)
            if b["ready"]:
                bins[key]=dest/"bench"
                b["archive_sha256"]=digest(dest/"libtested.a")
                if a.upstream_tools:
                    b["upstream_tools"]=upstream.build(name,src,dest,parent/"config",cc,gcc,a.opt,a.timeout,compile_one,digest)
                    for tool,rec in b["upstream_tools"].items():
                        print(f"{name} {key} {tool}:",rec.get("later_command","BUILD FAILED"),flush=True)
                        failed |= not rec["ready"]
            else:failed=True
            save()
        if a.build_only:
            r["runtime_status"]="not requested";save();continue
        ref=r["builds"][0]["key"]
        if ref not in bins:
            r["oracle_error"]="reference did not build; no timed results";failed=True;save();continue
        n=a.count or (2048 if a.size=="smoke" else FULL[name]);r["count"]=n
        oracle=invoke(bins[ref],n,parent,a.timeout,None,name);r["gcc_oracle"]=oracle
        if not oracle["valid"]:
            print(name,"GCC oracle failed:",oracle.get("stderr","timeout"),file=sys.stderr)
            failed=True;save();continue
        for rnd in range(a.rounds):
            entries=[(k,"regular") for k in bins]+[(ref,"AA")];rng.shuffle(entries)
            for k,slot in entries:
                row=invoke(bins[k],n,parent,a.timeout,oracle["stdout"],name)
                row.update(key=k,slot=slot,round=rnd);r["runs"].append(row);failed|=not row["valid"];save()
        for k in bins:
            vals=[x for x in r["runs"] if x["key"]==k and x["slot"]=="regular"]
            if len(vals)==a.rounds and all(x["valid"] for x in vals):
                r["summary"].append(dict(key=k,n=a.rounds,phases={ph:{
                    "wall_s":statistics.median(x["phases"][ph]["wall"] for x in vals),
                    "cpu_s":statistics.median(x["phases"][ph]["cpu"] for x in vals),
                    "peak_rss_kib":statistics.median(x["phases"][ph]["peak_rss_kib"] for x in vals)}
                    for ph in sorted(PHASES[name])}))
        save()
    print("Raw correctness, commands, TU/phase metrics and A/A runs:",result)
    return int(failed)

if __name__=="__main__":
    sys.exit(main())
