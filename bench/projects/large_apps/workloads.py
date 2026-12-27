"""Run only explicitly built local binaries. No services or network dependencies."""
import contextlib
import hashlib
import json
import math
import os
import random
import socket
import statistics
import subprocess
import tempfile
import time
from pathlib import Path

from driver import validate_cpython_modes, HERE, PINS, digest, outside, write


def base_env(home):
    return {"PATH":os.environ["PATH"],"HOME":str(home),"LC_ALL":"C","TZ":"UTC",
            "GIT_CONFIG_NOSYSTEM":"1","GIT_CONFIG_GLOBAL":"/dev/null","GIT_ATTR_NOSYSTEM":"1",
            "PYTHONHASHSEED":"0","PYTHONNOUSERSITE":"1","PYTHONDONTWRITEBYTECODE":"1"}


def timed_cmd(cmd,cwd,env):
    # Flush data and hash output outside the process time. Avoid holding packs in RAM.
    with tempfile.TemporaryFile() as output, tempfile.TemporaryFile() as err:
        t=time.perf_counter()
        p=subprocess.Popen(cmd,cwd=cwd,env=env,stdout=output,stderr=err)
        _, st, ru=os.wait4(p.pid,0); p.returncode=os.waitstatus_to_exitcode(st)
        wall=time.perf_counter()-t
        if p.returncode:
            err.seek(0)
            raise RuntimeError(f"{cmd}: exit {p.returncode}: {err.read(4096)!r}")
        output.seek(0,2); size=output.tell(); output.seek(0)
        if not size: raise ValueError(f"{cmd}: empty output")
        h=hashlib.file_digest(output,"sha256").hexdigest()
        output.seek(0)
        return {"sha256":h,"bytes":size,"wall_s":wall,"child_cpu_s":ru.ru_utime+ru.ru_stime,
                "peak_rss_kib":ru.ru_maxrss,"preview":output.read(160).hex(),"command":list(map(str,cmd))}


def fixture_size(scale):
    # commits, files, rows per file
    return (24, 24, 40) if scale == "smoke" else (1024, 256, 180)


def make_git_repo(git,root,scale,env):
    bare=root/"fixture.git"
    subprocess.run([git,"init","--bare","--initial-branch=main","--template=",bare],env=env,check=True,stdout=subprocess.DEVNULL)
    n,files,lines=fixture_size(scale)
    fixture=root/"fast-import.txt"
    def put(s): stream.write(s.encode("ascii"))
    with fixture.open("wb") as stream:
        for i in range(n):
            put(f"commit refs/heads/main\nmark :{i+1}\ncommitter Corpus <corpus@example.invalid> {1600000000+i} +0000\ndata {len(str(i))+6}\nstep {i}\n")
            if i: put(f"from :{i}\n")
            for j in range(files if not i else 8):
                idx=(i*7+j)%files
                body="".join(f"row={k:03} key={idx:03} value={(k*977+idx*41+(i if (k+idx+i)%7==0 else 0)) % 100000:05}\n" for k in range(lines))
                put(f"M 100644 inline dir{idx%10:02}/f{idx:03}.txt\ndata {len(body)}\n{body}\n")
            put("\n")
        put("done\n")
    with fixture.open("rb") as stream:
        subprocess.run([git,"fast-import","--quiet"],cwd=bare,env=env,stdin=stream,check=True)
    count=int(subprocess.check_output([git,"rev-list","--count","main"],cwd=bare,env=env))
    if count!=n: raise ValueError("fixture commit count")
    oldest=subprocess.check_output([git,"rev-list","--max-parents=0","main"],cwd=bare,env=env,text=True).strip()
    head=subprocess.check_output([git,"rev-parse","main"],cwd=bare,env=env,text=True).strip()
    return bare,oldest,{"head":head,"oldest":oldest,"input_sha256":digest(fixture),"commits":n}


def wire(parts):
    return b"*%d\r\n" % len(parts) + b"".join(b"$%d\r\n"%len(p)+p+b"\r\n" for p in parts)


def recv(f):
    tag=f.read(1); line=f.readline(1024)
    if not tag or not line.endswith(b"\r\n"): raise RuntimeError("truncated RESP")
    line=line[:-2]
    if tag in (b"+",b":"): return line
    if tag==b"$":
        length=int(line)
        if length<0 or length>1024*1024: raise RuntimeError("unexpected RESP length")
        payload=f.read(length)
        if len(payload)!=length or f.read(2)!=b"\r\n": raise RuntimeError("truncated RESP bulk")
        return payload
    raise RuntimeError(f"server error/invalid response {tag!r} {line[:160]!r}")


@contextlib.contextmanager
def valkey_server(binary,env):
    with tempfile.TemporaryDirectory(prefix="air-valkey-",dir="/tmp") as tmp:
        path=Path(tmp)/"s"
        cmd=[binary,"--port","0","--unixsocket",str(path),"--unixsocketperm","700",
             "--dir",tmp,"--save","","--appendonly","no","--daemonize","no","--protected-mode","yes",
             "--maxmemory","0","--io-threads","1"]
        with open(Path(tmp)/"server.log","wb") as log:
            proc=subprocess.Popen(cmd,env=env,cwd=tmp,stdout=log,stderr=subprocess.STDOUT)
        so=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM); so.settimeout(30)
        try:
            until=time.monotonic()+15
            while True:
                if proc.poll() is not None:
                    raise RuntimeError((Path(tmp)/"server.log").read_text(errors="replace")[-1400:])
                try: so.connect(str(path)); break
                except (FileNotFoundError,ConnectionRefusedError):
                    if time.monotonic()>=until: raise RuntimeError("private UNIX socket startup timed out")
                    time.sleep(.02)
            yield so,proc,cmd
        finally:
            so.close()
            if proc.poll() is None:
                proc.terminate()
                try: proc.wait(timeout=5)
                except subprocess.TimeoutExpired: proc.kill();proc.wait()


def valkey(binary,scale,env):
    n=1024 if scale=="smoke" else 1048576
    stride=1 if scale=="smoke" else 256
    with valkey_server(binary,env) as (so,proc,cmd):
        with so.makefile("rb") as f:
            def command(*parts):
                so.sendall(wire(parts)); return recv(f)
            if command(b"PING")!=b"PONG": raise ValueError("PING")
            def key(i): return b"k:%08x"%i
            def value(i): return b"v:%08x:"%i+b"abcdef"*8
            times={}; p99={}; counts={}; h=hashlib.sha256()
            for op in ("SET","GET"):
                samples=[]; start=time.perf_counter()
                for i in range(n):
                    j=i if op=="SET" else ((i*65537+17) % n)
                    v=value(j); k=key(j); sampled=i%stride==0
                    if sampled: tick=time.perf_counter_ns()
                    ans=command(b"SET",k,v) if op=="SET" else command(b"GET",k)
                    if sampled: samples.append(time.perf_counter_ns()-tick)
                    if ans != (b"OK" if op=="SET" else v): raise ValueError(f"{op} reply mismatch at {i}")
                    if op=="GET": h.update(ans)
                times[op]=time.perf_counter()-start
                p99[op]=sorted(samples)[math.ceil(.99*len(samples))-1]/1000
                counts[op]=len(samples)
            if int(command(b"DBSIZE"))!=n: raise ValueError("DBSIZE")
            info=command(b"INFO",b"memory")
            if b"mem_allocator:libc" not in info: raise ValueError("server not using required libc allocator")
            so.sendall(wire((b"SHUTDOWN",b"NOSAVE")))
        _,st,ru=os.wait4(proc.pid,0); proc.returncode=os.waitstatus_to_exitcode(st)
        if proc.returncode: raise RuntimeError(f"server exit {proc.returncode}")
        return {"sha256":h.hexdigest(),"keys":n,"wall_s":sum(times.values()),"phase_s":times,
                "phase_ops_s":{k:n/v for k,v in times.items()},"roundtrip_p99_us":p99,
                "sample_count":counts,"server_cpu_including_startstop_s":ru.ru_utime+ru.ru_stime,
                "peak_rss_kib":ru.ru_maxrss,"command":cmd}


def load_build(dir):
    d=json.loads((dir/"build.json").read_text())
    if d["status"]!="ok": raise ValueError(f"no usable successful build: {dir}")
    if d["pin"]!=PINS[d["app"]] or digest(d["binary"])!=d["binary_sha256"]: raise ValueError("pin/binary mismatch")
    return d


def compare(a):
    ref=load_build(a.reference); app=ref["app"]; arms={"A":ref,"AA":ref}
    if a.candidate:
        cand=load_build(a.candidate)
        if (app,ref["pin"],ref["opt"])!=(cand["app"],cand["pin"],cand["opt"]):
            raise ValueError("the two arms differ in project, pin, or requested optimization level")
        arms["B"]=cand
    modes=validate_cpython_modes(arms,a.allow_cpython_mode_mismatch)
    if a.cpu is not None: os.sched_setaffinity(0,{a.cpu})
    out=outside(a.out); out.mkdir(parents=True,exist_ok=False)
    home=out/"home";home.mkdir();env=base_env(home)
    rep={"app":app,"scale":a.scale,"rounds":a.rounds,"cpu_affinity":sorted(os.sched_getaffinity(0)),
         "pins":ref["pin"],"harness":{p:digest(HERE/p) for p in ("driver.py","workloads.py","python_case.py")},
         "builds":{k:{"binary":v["binary"],"sha256":v["binary_sha256"],"compiler":v["compiler"],
                       "tool_sha256":v["compiler_sha256"],"label":v["label"]} for k,v in arms.items()},
         "samples":[],"summary":{}}
    if modes:rep["cpython_interpreter_modes"]=modes
    if app=="git":
        cwd,old,rep["fixture"]=make_git_repo(ref["binary"],out,a.scale,env)
        payload={"rev-list":["rev-list","--topo-order","--objects","--all"],
                 "diff":["diff","--no-color","--no-ext-diff","--no-renames","--patch",old,"main"],
                 "pack":["-c","pack.threads=1","pack-objects","--no-reuse-delta","--no-reuse-object","--stdout","--all"]}
    elif app=="cpython":
        cwd=out
        payload={k:["-B","-S",str(HERE/"python_case.py"),k,a.scale] for k in ("dict","graph")}
    else: payload={"set-get":[]};cwd=out
    def run(case,k):
        b=arms[k]["binary"]
        return valkey(b,a.scale,env) if app=="valkey" else timed_cmd([b,*payload[case]],cwd,env)
    dest=out/"results.json";write(dest,rep)
    try:
        # Untimed correctness/warmup pass. A/A uses the identical reference binary.
        expected={case:run(case,"A")["sha256"] for case in payload}
        rep["reference_oracles"]=expected
        for case in payload:
            for k in arms:
                if run(case,k)["sha256"]!=expected[case]: raise ValueError(f"{k} {case}: warmup oracle mismatch")
        rng=random.Random(47937)
        for rnd in range(a.rounds):
            for case in payload:
                order=list(arms);rng.shuffle(order)
                for k in order:
                    row=run(case,k);row.update(arm=k,round=rnd,case=case,valid=row["sha256"]==expected[case])
                    rep["samples"].append(row);write(dest,rep)
                    if not row["valid"]: raise ValueError(f"{k} {case}: timed oracle mismatch")
        for case in payload:
            seq={k:[r['wall_s'] for r in rep['samples'] if r['case']==case and r['arm']==k] for k in arms}
            rep["summary"][case]={k+"/A_wall_ratio":statistics.median(y/x for x,y in zip(seq["A"],seq[k]))
                                  for k in arms if k!="A"}
        rep["status"]="ok"
    except (OSError,ValueError,RuntimeError,subprocess.SubprocessError) as e:
        rep["status"]="failed";rep["error"]=str(e);raise
    finally:
        write(dest,rep)
    print(f"{app}: {len(rep['samples'])} checked runs; {dest}",flush=True)
    return 0
