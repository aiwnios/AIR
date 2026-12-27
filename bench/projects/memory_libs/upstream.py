"""Build upstream's own drivers against an already-complete target-built archive."""
import re
import shlex


def configured_tool_libraries(name, cfg):
    """Match the optional console libraries detected by upstream CMake."""
    if name not in ("pcre2", "libxml2"):
        return [], []
    config = (cfg/"config.h").read_text()
    def enabled(macro):
        return re.search(r"^\s*#\s*define\s+"+re.escape(macro)+r"\s+1\b", config, re.M) is not None
    if name == "libxml2":
        return [], (["-lhistory"] if enabled("HAVE_LIBHISTORY") else []) + (
            ["-lreadline"] if enabled("HAVE_LIBREADLINE") else [])
    cache = {}
    for line in (cfg/"CMakeCache.txt").read_text().splitlines():
        if line.startswith(("#", "//")) or "=" not in line:
            continue
        key, value = line.split("=", 1)
        if value and not value.endswith("-NOTFOUND"):
            cache[key.split(":", 1)[0]] = value
    for macro, prefix, fallback in (("SUPPORT_LIBREADLINE", "READLINE", "-lreadline"),
                                    ("SUPPORT_LIBEDIT", "EDITLINE", "-ledit")):
        if enabled(macro):
            include = cache.get(prefix + "_INCLUDE_DIR")
            flags = ["-I"+include] if include else []
            libs = [cache.get(prefix + "_LIBRARY", fallback)]
            if cache.get("NCURSES_LIBRARY"):
                libs.append(cache["NCURSES_LIBRARY"])
            return flags, libs
    return [], []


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
        tools={"pcre2test":[base/"pcre2test.c",base/"pcre2posix.c"],
               "pcre2grep":[base/"pcre2grep.c"]}
    else:
        flags+=["-DLIBXML_STATIC",'-DSYSCONFDIR="/etc"',"-I"+str(cfg),
                "-I"+str(src),"-I"+str(src/"include")]
        tools={"xmllint":[src/"xmllint.c"]}
    console_flags, console_libs = configured_tool_libraries(name, cfg)
    flags += console_flags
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
        libs=console_libs
        if tool=="pcre2grep":
            config=(cfg/"config.h").read_text()
            libs=[lib for macro,lib in (("SUPPORT_LIBZ","-lz"),("SUPPORT_LIBBZ2","-lbz2"))
                  if re.search(r"^\s*#\s*define\s+"+macro+r"\s+1\b",config,re.M)]
        rec["link"]=compile_one([gcc,*objs,dest/"libtested.a",*libs,"-pthread","-lm","-ldl","-o",binary],
                                d/(tool+"-link.log"),timeout)
        if rec["link"]["rc"]:continue
        rec.update(ready=True,binary_sha256=digest(binary))
        if tool=="pcre2test":
            rec["later_command"]=shlex.join(map(str,[binary,"-8","-tm","1",src/"testdata/testinput1"]))
        elif tool=="pcre2grep":
            rec["later_command"]=shlex.join(map(str,[binary,"-c","^[a-zA-Z]",src/"testdata/testinput1"]))
        elif tool=="xmllint":
            rec["later_command"]=shlex.join(map(str,[binary,"--nonet","--noout","--timing",src/"test/XPath/docs/simple"]))
        elif tool=="mtest":
            rec["later_command"]='D=$(mktemp -d); mkdir "$D/testdb"; (cd "$D" && '+shlex.quote(str(binary))+')'
        else:
            rec["later_command"]=shlex.join(map(str,[binary,"-V"]))
    return result
