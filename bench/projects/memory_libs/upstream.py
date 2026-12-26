"""Build upstream's own drivers against an already-complete target-built archive."""
import shlex


def build(name, src, dest, cfg, cc, gcc, opt, timeout, compile_one, digest):
    d=dest/"upstream"; d.mkdir()
    flags=["-std=gnu17","-"+opt,"-DNDEBUG","-ffp-contract=off"]
    if name=="lmdb":
        base=src/"libraries/liblmdb"; flags+=["-pthread","-I"+str(base)]
        tools={"mtest":[base/"mtest.c"],"mdb_stat":[base/"mdb_stat.c"]}
    elif name=="pcre2":
        base=src/"src"; flags+=["-DHAVE_CONFIG_H","-DPCRE2_STATIC","-I"+str(cfg),"-I"+str(base)]
        # pcre2test reads internals and requires the POSIX shim in addition
        # to pcre2-8. Both translation units use the *tested* compiler.
        tools={"pcre2test":[base/"pcre2test.c",base/"pcre2posix.c"]}
    else:
        flags+=["-DLIBXML_STATIC",'-DSYSCONFDIR="/etc"',"-I"+str(cfg),
                "-I"+str(src),"-I"+str(src/"include")]
        tools={"xmllint":[src/"xmllint.c"]}
    result={}
    for tool,sources in tools.items():
        rec=result[tool]={"compiler":cc,"tus":[],"ready":False}
        objs=[]
        for f in sources:
            obj=d/(f.stem+".o")
            per_tu=["-DPCRE2_CODE_UNIT_WIDTH=8"] if name=="pcre2" and f.name=="pcre2posix.c" else []
            r=compile_one([cc,*flags,*per_tu,"-c",f,"-o",obj],d/(f.stem+".log"),timeout)
            r["source_sha256"]=digest(f);rec["tus"].append(r)
            if r["rc"]==0:objs.append(obj)
        if len(objs)!=len(sources):continue
        binary=d/tool
        rec["link"]=compile_one([gcc,*objs,dest/"libtested.a","-pthread","-lm","-ldl","-o",binary],
                                d/(tool+"-link.log"),timeout)
        if rec["link"]["rc"]:continue
        rec.update(ready=True,binary_sha256=digest(binary))
        if tool=="pcre2test":
            rec["later_command"]=shlex.join(map(str,[binary,"-8","-tm","1",src/"testdata/testinput1"]))
        elif tool=="xmllint":
            rec["later_command"]=shlex.join(map(str,[binary,"--nonet","--noout","--timing",src/"test/XPath/docs/simple"]))
        elif tool=="mtest":
            rec["later_command"]='D=$(mktemp -d); mkdir "$D/testdb"; (cd "$D" && '+shlex.quote(str(binary))+')'
        else:
            rec["later_command"]=shlex.join(map(str,[binary,"-V"]))
    return result
