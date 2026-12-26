"""Build the pinned v3.0.0 upstream benchmark launcher, without executing it."""
import shlex


def build(src, enki, dest, archive, cc, cxx, opt, isa, timed_compile, sha):
    dest.mkdir()
    original=src/"benchmark/main.c"; data=original.read_bytes()
    typo=b"(int)return sysconf( _SC_NPROCESSORS_ONLN );"
    if data.count(typo)!=1:
        raise ValueError("the pinned v3.0.0 Unix launcher typo did not match exactly once")
    main=dest/"main_linux.c"
    main.write_bytes(data.replace(typo,b"return (int)sysconf( _SC_NPROCESSORS_ONLN );"))
    receipt=dict(engine_archive=str(archive),engine_sha256=sha(archive),compiler=cc,cxx=cxx,
                 launcher_sha256=sha(original),linux_copy_sha256=sha(main),tus=[],ready=False)
    include=["-I"+str(src/"include"),"-I"+str(src/"src"),"-I"+str(src/"extern/simde"),"-I"+str(enki/"src")]
    scenes=("joint_grid","large_pyramid","many_pyramids","smash","tumbler")
    sources=[main]+[src/"benchmark"/(f+".c") for f in scenes]
    objects=[]
    for f in [*sources,enki/"src/TaskScheduler.cpp",enki/"src/TaskScheduler_c.cpp"]:
        obj=dest/(f.stem+".o")
        if f.suffix==".cpp":
            # enkiTS is C++ and is support code only (no Box2D engine TU).
            argv=[cxx,"-std=c++17","-O2","-DNDEBUG","-pthread","-I"+str(enki/"src")]
        else:
            argv=[cc,"-std=gnu17","-"+opt,"-DNDEBUG","-ffp-contract=off",*isa,*include]
        r=timed_compile([*argv,"-c",f,"-o",obj],obj.with_suffix(".log"))
        r.update(source_sha256=sha(f),source=str(f));receipt["tus"].append(r)
        if r["rc"]==0:objects.append(obj)
    if len(objects)!=len(sources)+2:
        return receipt
    exe=dest/"box2d-upstream-benchmark"; argv=[cxx,*objects,archive,"-lm","-pthread","-o",exe]
    receipt["link"]=timed_compile(argv,dest/"link.log")
    if receipt["link"]["rc"]==0:
        receipt.update(ready=True,binary_sha256=sha(exe),
                       later_command="cd "+shlex.quote(str(dest))+" && ./box2d-upstream-benchmark -t=1")
    return receipt
