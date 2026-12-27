"""Use unmodified, pinned upstream benchmark programs. No downloads or pip during run."""
import csv
import json
import os
import shlex
import shutil
import socket
import subprocess
import tarfile
import tempfile
import time
import zipfile
from pathlib import Path

from driver import validate_cpython_modes, HERE, digest, outside, write
from workloads import base_env, load_build, make_git_repo, recv, wire

GIT_TESTS=("p0001-rev-list.sh","p4000-diff-algorithms.sh","p5302-pack-index.sh")
PY_TESTS=("richards","deltablue","nbody")


def logged(cmd,cwd,env,path):
    with path.open("wb") as stream:
        r=subprocess.run(cmd,cwd=cwd,env=env,stdout=stream,stderr=subprocess.STDOUT,timeout=3600)
    if r.returncode: raise RuntimeError(f"exit {r.returncode}: {cmd}; see {path}")
    return list(map(str,cmd))


def python_assets(cache,out):
    assets=json.loads((HERE/"support.json").read_text()); site=out/"harness-site";site.mkdir()
    for name,pin in assets.items():
        p=cache/name
        if digest(p)!=pin["sha256"]: raise ValueError(f"wrong pinned asset {p}")
        if name.endswith(".whl"):
            with zipfile.ZipFile(p) as wheel: wheel.extractall(site)
        else:
            with tarfile.open(p) as ar: ar.extractall(out/"suite",filter="data")
    suite,=list((out/"suite").iterdir())
    return site,suite/"pyperformance/data-files/benchmarks",assets


def git_tests(d,fixture,out,env,rounds):
    src=Path(d["src"]);perf=src/"t/perf"; records=[]
    # Invoke each upstream test directly so a failed first script cannot be
    # masked by a later successful shell test or report aggregation.
    if not Path("/usr/bin/time").is_file(): raise ValueError("Git t/perf requires GNU time in /usr/bin/time")
    # Git 2.48 sources GIT-BUILD-OPTIONS *after* reading the environment,
    # resetting the fixture and repeat count. Keep the original build intact.
    build=out/"build"
    build.mkdir()
    for name in ("git","bin-wrappers","t","templates"):
        (build/name).symlink_to(src/name)
    options=build/"GIT-BUILD-OPTIONS"
    options.write_text((src/options.name).read_text() + "\n" + "".join(
        f"{key}={shlex.quote(str(value))}\n" for key,value in
        (("GIT_PERF_REPO",fixture),("GIT_PERF_LARGE_REPO",fixture),("GIT_PERF_REPEAT_COUNT",rounds))))
    e=dict(env,GIT_BUILD_DIR=str(build),TEST_OUTPUT_DIRECTORY_OVERRIDE=str(out))
    for script in GIT_TESTS:
        if not (src/"t/helper/test-tool").is_file() or not (src/"bin-wrappers/git").is_file():
            raise ValueError("pinned Git test helpers or bin-wrappers missing; see build instructions")
        log=out/(script+".log")
        argv=logged(["sh","./"+script],perf,e,log)
        if any(line.startswith("not ok") for line in log.read_text(errors="replace").splitlines()):
            raise RuntimeError(f"upstream Git test failure in {log}")
        files=sorted((out/"test-results").glob(script[:-3]+".*.result"))
        if not files: raise RuntimeError("no per-test timing files; inspect "+str(log))
        for f in files: shutil.copy2(f,out/f.name)
        records.append(dict(command=argv,source_sha256=digest(perf/script),files=[f.name for f in files]))
    return records


def server_benchmark(d,client,out,env,scale,rounds,pipeline):
    records=[]
    for i in range(rounds):
        with tempfile.TemporaryDirectory(prefix="air-valkey-",dir="/tmp") as t:
            sock=Path(t)/"s";log=out/f"server-{i}.log"
            argv=[d["binary"],"--port","0","--unixsocket",str(sock),"--unixsocketperm","700",
                  "--dir",t,"--save","","--appendonly","no","--daemonize","no","--protected-mode","yes",
                  "--maxmemory","0","--io-threads","1"]
            with log.open("wb") as stream:
                server=subprocess.Popen(argv,cwd=t,env=env,stdout=stream,stderr=subprocess.STDOUT)
            try:
                limit=time.monotonic()+15
                while not sock.exists():
                    if server.poll() is not None or time.monotonic()>limit: raise RuntimeError("server not ready: "+str(log))
                    time.sleep(.02)
                with socket.socket(socket.AF_UNIX,socket.SOCK_STREAM) as s:
                    s.settimeout(10);s.connect(str(sock));s.sendall(wire((b"INFO",b"memory")))
                    with s.makefile("rb") as f: info=recv(f)
                if b"mem_allocator:libc" not in info: raise ValueError("Valkey allocator mismatch")
                n=4096 if scale=="smoke" else 1048576
                cmd=[client,"-s",str(sock),"-t","set,get","-n",str(n),"-r",str(n),"-c","1","-P",str(pipeline),"-d","64","--seed","47937","--csv"]
                raw=out/f"benchmark-{i}.csv"
                logged(cmd,t,env,raw)
                with raw.open() as f: rows=list(csv.DictReader(f))
                if {r.get("test","").upper() for r in rows}!={"SET","GET"} or any(float(r["rps"])<=0 for r in rows):
                    raise ValueError("invalid upstream CSV: "+str(raw))
                records.append(dict(server=argv,client=list(map(str,cmd)),rows=rows))
            finally:
                if server.poll() is None:
                    server.terminate()
                    try: server.wait(10)
                    except subprocess.TimeoutExpired:server.kill();server.wait()
    return records


def official(a):
    ref=load_build(a.reference);app=ref["app"];arms={"reference":ref}
    if a.valkey_pipeline != 1 and app != "valkey":
        raise ValueError("--valkey-pipeline only applies to Valkey")
    if app == "valkey" and (4096 if a.scale == "smoke" else 1048576) % a.valkey_pipeline:
        raise ValueError("pipeline must divide the request count")
    if a.candidate:
        c=load_build(a.candidate)
        if (c["app"],c["pin"],c["opt"])!=(app,ref["pin"],ref["opt"]): raise ValueError("mismatched arms")
        arms["candidate"]=c
    modes=validate_cpython_modes(arms,a.allow_cpython_mode_mismatch)
    if a.cpu is not None: os.sched_setaffinity(0,{a.cpu})
    out=outside(a.out);out.mkdir(parents=True,exist_ok=False)
    (out/"home").mkdir();env=base_env(out/"home")
    report={"app":app,"pin":ref["pin"],"scale":a.scale,"rounds":a.rounds,"affinity":sorted(os.sched_getaffinity(0)),
            "source_sha256":digest(__file__),"builds":{k:{"sha256":v["binary_sha256"],"compiler":v["compiler_sha256"]} for k,v in arms.items()},
            "results":{},"status":"running"}
    if modes:report["cpython_interpreter_modes"]=modes
    write(out/"upstream.json",report)
    try:
        if app=="git":
            fixture,_,report["fixture"]=make_git_repo(ref["binary"],out,a.scale,env)
        elif app=="cpython":
            site,suite,report["assets"]=python_assets(outside(a.cache),out)
        else:
            client=Path(ref["src"])/"src/valkey-benchmark"
            report["pipeline"]=a.valkey_pipeline
            report["fixed_reference_client_sha256"]=digest(client)
        for label,b in arms.items():
            dest=out/label;dest.mkdir()
            if app=="git": obs=git_tests(b,fixture,dest,env,a.rounds)
            elif app=="valkey": obs=server_benchmark(b,client,dest,env,a.scale,a.rounds,a.valkey_pipeline)
            else:
                obs=[]
                for name in PY_TESTS:
                    p=suite/f"bm_{name}"/"run_benchmark.py"
                    target=dest/(name+".json")
                    cmd=[b["binary"],"-B",p,"--inherit-environ","PYTHONPATH,PYTHONHASHSEED,PYTHONNOUSERSITE",
                         "--processes",str(a.rounds),"--values","1" if a.scale=="smoke" else "5",
                         "--warmups","1","--output",target]
                    if a.scale=="smoke":cmd+=["--loops","1"]
                    logged(cmd,dest,dict(env,PYTHONPATH=str(site)),dest/(name+".log"))
                    raw=json.loads(target.read_text())
                    if not raw.get("benchmarks"):raise ValueError("no pyperf measurements")
                    obs.append(dict(command=list(map(str,cmd)),source_sha256=digest(p),output=target.name))
            report["results"][label]=obs;write(out/"upstream.json",report)
        report["status"]="ok"
    except (RuntimeError, ValueError, OSError, subprocess.SubprocessError) as e:
        report["status"]="failed";report["error"]=str(e);raise
    finally:
        write(out/"upstream.json",report)
    print(out/"upstream.json")
    return 0
