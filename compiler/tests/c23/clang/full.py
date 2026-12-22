#!/usr/bin/env python3
"""Inventory all pinned clang/test RUN scripts and conservatively replay native C.
No upstream shell command or generated binary is executed.
"""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from functools import lru_cache
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import sys
import subprocess as sp
import tempfile

from native import comments
from run import PIN, executable

PREFIX = Path("clang/test")
DIRECTIVE = re.compile(r"^\s*(?:(?://|#|;|/\*|\*|--|!)\s*)?(RUN|REQUIRES|UNSUPPORTED|XFAIL):\s*(.*)")
DIALECT = dict(c90="c89", c9x="c99", c1x="c11", c18="c17", c2x="c23",
               gnu90="gnu89", gnu9x="gnu99", gnu1x="gnu11", gnu18="gnu17", gnu2x="gnu23")
SUPPORT = {prefix + mode for prefix in ("c", "gnu")
           for mode in ("89", "99", "11", "17", "23", "2y")}
TRIPLES = {"x86_64", "x86_64-linux", "x86_64-linux-gnu",
           "x86_64-unknown-linux", "x86_64-unknown-linux-gnu", "x86_64-pc-linux-gnu"}
FLAGS = {
    "-E","-fsyntax-only","-P","-dM","-ffreestanding","-fhosted",
    "-fshort-wchar","-fno-short-wchar","-fsigned-char","-funsigned-char",
    "-fno-strict-aliasing","-fno-builtin","-fno-stack-protector","-fno-short-enums",
    "-Wall","-Wextra","-Werror","-Wno-error","-pedantic","-pedantic-errors","-Wpedantic","-Wno-pedantic","-w",
    "-Wunused-result","-Wno-unused-result","-Wdeprecated-declarations",
    "-Wno-deprecated-declarations","-Wunused-variable","-Wno-unused-variable",
    "-Wunused-parameter","-Wno-unused-parameter","-Wunused-label","-Wno-unused-label",
    "-Wundef","-Wno-undef","-Werror=date-time","-Wno-error=date-time",
}
PAIR = {"-I","-isystem","-include","-D","-U","--embed-dir","--embed-directory"}
STAGE = {"-emit-llvm","-emit-llvm-bc","-emit-llvm-only","-emit-obj","-emit-pch","-S","-c",
         "-ast-print","-ast-dump","-ast-dump=json","-fdump-record-layouts","-analyze",
         "-rewrite-objc","-###","-fclangir","-emit-cir","-frewrite-includes"}
FCFLAG = {"--strict-whitespace","--match-full-lines","--allow-empty","--enable-var-scope"}
FCOPTION = {"--check-prefix","--check-prefixes","--implicit-check-not"}
FAKE_COMPILERS = {"cc","gcc","g++","clang","clang++","c++","cc1","cc1plus"}
DIAG = re.compile(r"^(.+?):(\d+):(?:\d+:)? (fatal error|error|warning|note|remark): (.*)$", re.M)
DIAG_ERROR = re.compile(r"^(?:[^:\n]+: )?(?:fatal )?error:",re.M)

class Skip(Exception):
    pass

def run(argv, cwd, env, timeout, data=None, merge=False):
    return sp.run(argv, cwd=cwd, env=env, input=data, stdout=sp.PIPE,
                  stderr=sp.STDOUT if merge else sp.PIPE, timeout=timeout)

def tracked(root):
    def git(*args):
        return sp.check_output(["git","-C",root,*args])
    if git("rev-parse","HEAD").decode().strip() != PIN:
        raise ValueError(f"official source HEAD is not {PIN}")
    files = [Path(os.fsdecode(f)) for f in git("ls-tree","-rz","--name-only","HEAD",str(PREFIX)).split(b"\0") if f]
    if git("diff","--name-only","HEAD","--",str(PREFIX)).strip():
        raise ValueError("tracked upstream test files modified")
    missing = [str(p) for p in files if not ((root/p).is_file() or (root/p).is_symlink())]
    if missing:
        raise ValueError(f"upstream checkout incomplete: {len(missing)} files missing, first {missing[0]}")
    return files

def directives(text):
    cases, constraints = [], []
    start, tail = 0, ""
    for line, raw in enumerate(text.splitlines(),1):
        m = DIRECTIVE.match(raw)
        if not m:
            continue
        tag, body = m.groups()
        body = body.removesuffix("*/").strip()
        if tag != "RUN":
            constraints.append((tag,body))
            continue
        if not tail:
            start = line
        if body.endswith("\\"):
            tail += body[:-1] + " "
            continue
        cases.append((start,tail+body))
        tail = ""
    if tail:
        cases.append((start,tail+"%unterminated-continuation"))
    return cases, constraints

# Do not assume an arbitrary lit feature is absent. The upstream site config
# is build-specific and not executed. Only verified host/target facts are known.
TRUE = {"system-linux","x86-registered-target","native","shell","posix"}
FALSE = {"system-windows","system-darwin","system-freebsd","system-netbsd",
         "system-aix","system-zos","system-solaris","system-haiku","system-openbsd"}
def gates(constraints):
    for kind, raw in constraints:
        if raw == "*":
            if kind != "REQUIRES":
                raise Skip("active-lit-" + kind.lower())
            continue
        # Keep complex/novel Boolean expressions visible as gated rows.
        words = [p.strip() for p in raw.split(",")]
        for term in words:
            negated = term.startswith("!")
            atom = term[1:] if negated else term
            if atom in TRUE:
                value = not negated
            elif atom in FALSE:
                value = negated
            else:
                raise Skip("unmapped-lit-" + kind.lower() + ":" + term)
            if (kind == "REQUIRES" and not value) or (kind != "REQUIRES" and value):
                raise Skip("active-lit-" + kind.lower() + ":" + term)

def mode_and_target(tokens, source):
    mode = "default-gnu17"
    target = "host-x86_64-linux"
    lang = "c" if source.suffix in (".c",".i") else "other"
    for i,t in enumerate(tokens):
        if t.startswith("-std="):
            mode = DIALECT.get(t[5:],t[5:])
        if t in ("-triple","-target","--target") and i+1<len(tokens):
            target = tokens[i+1]
        if t.startswith(("-triple=","--target=","-target=")):
            target = t.split("=",1)[1].strip("'\"")
        if t == "-x" and i+1<len(tokens):
            lang = tokens[i+1]
    return mode,target,lang

@dataclass
class Plan:
    oracle: list
    candidate: list
    verify: list
    prefixes: list
    check: list
    negative: bool
    merge: bool
    action: str

def substitute(s, source):
    result = s.replace("%S",str(source.parent)).replace("%s",str(source))
    if "%" in result:
        raise Skip("untranslated-lit-substitution")
    return result

def filecheck(tokens, source):
    if tokens[:2] != ["FileCheck","%s"]:
        raise Skip("non-FileCheck pipeline")
    argv = [str(source)]
    i = 2
    while i < len(tokens):
        flag = tokens[i]
        i += 1
        if not flag.startswith("-"):
            raise Skip("nonstandard FileCheck grammar")
        flag = "--" + flag.lstrip("-")
        key, eq, val = flag.partition("=")
        if key in FCFLAG and not eq:
            argv.append(key)
        elif key in FCOPTION:
            if not eq:
                if i == len(tokens):
                    raise Skip("missing FileCheck argument")
                val = tokens[i]; i += 1
            argv.append(key+"="+substitute(val,source))
        else:
            raise Skip("FileCheck option:"+key)
    return argv

def translate(tokens, source, mode, target, lang, tools):
    tokens=[tools.get("target","x86_64-unknown-linux-gnu") if t=="%target_triple" else t for t in tokens]
    if target=="%target_triple":
        target=tools.get("target","x86_64-unknown-linux-gnu")
    if lang != "c" or mode not in SUPPORT | {"default-gnu17"}:
        raise Skip("non-C-or-unsupported-dialect:"+lang+":"+mode)
    if target != "host-x86_64-linux" and not ({target} & TRIPLES):
        raise Skip("target-triple:"+target)
    if any(t in STAGE or t.startswith(("-emit-","-ast-dump","-fdump-")) for t in tokens):
        raise Skip("nonportable-codegen-ast-or-driver-artifact")
    if any(t in ("&&","||",";","<",">",">>","&") for t in tokens):
        raise Skip("shell-or-dependent-RUN")
    negative = tokens[:1] == ["not"]
    if negative:
        tokens = tokens[1:]
    if not tokens or tokens[0] not in ("%clang","%clang_cc1","%clang_cpp"):
        raise Skip("other-lit-tool")
    cc1 = tokens[0] == "%clang_cc1"
    cpp = tokens[0] == "%clang_cpp"
    tokens = tokens[1:]
    check=[]; merge=False
    if "|" in tokens:
        if tokens.count("|") != 1:
            raise Skip("compound pipeline")
        cut=tokens.index("|")
        check=filecheck(tokens[cut+1:],source)
        tokens=tokens[:cut]
    if tokens[-1:] == ["2>&1"]:
        merge=True; tokens=tokens[:-1]
    if "2>&1" in tokens or any(t.startswith((">","<")) for t in tokens):
        raise Skip("unsupported redirection")
    modeflag="-std="+("gnu17" if mode=="default-gnu17" else mode)
    reference=[tools["clang"]]
    candidate=[tools["aircc"],modeflag,"-x","c"]
    builtin=True
    no_system=cc1
    verify=[]; prefixes=[]
    actual_source=0; syntax=False; pp=cpp; explicit_c=False
    if cc1: reference += ["-cc1", "-nostdsysteminc"]
    if cpp: reference += ["-E"]
    if not cc1 and "-nostdinc" in tokens: builtin=False; no_system=True
    it=iter(tokens)
    for t in it:
        if t == "%s":
            actual_source+=1
            continue
        if t in ("-triple","-target","--target","-x"):
            val=next(it,None)
            if val is None: raise Skip("missing option argument")
            reference += [t,val]
            explicit_c |= t=='-x' and val=='c'
            continue
        if t.startswith(("-triple=","-target=","--target=","-std=")):
            reference.append(t)
            continue
        if t == "-Xclang":
            t=next(it,"")
            if not t.startswith("-verify"):
                raise Skip("Clang-only CC1 passthrough")
        if t == "-verify" or t.startswith("-verify="):
            value=t.partition("=")[2]
            prefixes.extend(value.split(",") if value else ["expected"])
            verify.extend([t] if cc1 else ["-Xclang",t])
            continue
        if t.startswith("-verify-"):
            raise Skip("unmapped Clang -verify policy")
        if t in PAIR:
            val=next(it,None)
            if val is None: raise Skip("missing option argument")
            val=substitute(val,source)
            reference += [t,val]; candidate += [t,val]; continue
        if t.startswith(("-D","-U","-I","--embed-dir=","--embed-directory=")):
            val=substitute(t,source)
            reference.append(val); candidate.append(val); continue
        if t == "-o":
            val=next(it,None)
            if val not in ("-","/dev/null"):
                raise Skip("writes upstream scratch artifact")
            if val == "/dev/null":
                raise Skip("discards output artifact")
            reference += ["-o","-"]; continue
        if t in ("-nostdinc","-nobuiltininc","-nostdlibinc"):
            if t != "-nostdlibinc": builtin=False
            if t != "-nobuiltininc": no_system=True
            reference.append(t); continue
        if t == "-O0":
            reference.append(t); candidate.append(t); continue
        if t not in FLAGS:
            raise Skip("untranslated-option:"+t)
        pp |= t=="-E"; syntax |= t=="-fsyntax-only"
        reference.append(t); candidate.append(t)
    if source.suffix==".i" and not explicit_c:
        raise Skip("preprocessed-input-language")
    if actual_source != 1:
        raise Skip("not one original source")
    if not pp and not syntax and not cc1:
        raise Skip("driver would link or run instead of checking syntax")
    if pp and syntax or prefixes and (pp or negative or check):
        raise Skip("combined incompatible oracle controls")
    if not pp and check and not merge:
        raise Skip("no portable checked output")
    if pp and "-E" not in candidate:
        candidate.append("-E")
    if not pp and "-fsyntax-only" not in candidate:
        candidate.append("-fsyntax-only")
    if no_system:
        candidate.append("-nostdinc")
    if not builtin and not no_system:
        raise Skip("suppress builtin includes but preserve system include search")
    if builtin and no_system:
        candidate += ["-isystem",tools["air_include"]]
    if builtin and cc1:
        reference += ["-internal-isystem",tools["clang_include"]]
    reference.append(str(source)); candidate.append(str(source))
    return Plan(reference,candidate,verify,prefixes,check,negative,merge,
                "preprocess" if pp else "diagnostics" if prefixes else "syntax-exit")

@dataclass(frozen=True)
class VerifyRegex:
    expression: str
    spelling: str

    def __str__(self):
        return self.spelling


@lru_cache(maxsize=8192)
def match_regex(expression, message):
    # LLVM -verify uses POSIX extended regexes, not Python/Perl regexes.
    # The message has already been extracted from a single diagnostic line.
    # grep is just the regex engine: no upstream command, substitution or
    # shell is run. Force the same bytewise locale as the Clang oracle.
    try:
        p = sp.run(["grep", "-E", "-q", "--", expression],
                   input=(message + "\n").encode(), stdout=sp.DEVNULL,
                   stderr=sp.PIPE, env={"PATH": os.defpath, "LC_ALL": "C",
                                        "POSIXLY_CORRECT": "1"}, timeout=5)
    except (OSError, sp.TimeoutExpired):
        raise Skip("POSIX regex engine unavailable")
    if p.returncode not in (0, 1) or p.stderr:
        raise Skip("invalid or unsupported POSIX verify regex")
    return p.returncode == 0


def verify_regex(comment, start):
    # Within expected-error-re {{...}}, only nested {{...}} spans are regex.
    # Literal text around each span is significant, including punctuation.
    parts = []
    pos = start
    seen = False

    def escape_literal(text):
        return re.sub(r"[.\^$*+?{}\[\]\\|()]", lambda m: "\\" + m[0], text)

    while True:
        opening = comment.find("{{", pos)
        end = comment.find("}}", pos)
        if end < 0:
            raise Skip("unterminated verify regex pattern")
        if opening < 0 or end < opening:
            if not seen:
                raise Skip("verify regex annotation without an embedded regex")
            parts.append(escape_literal(comment[pos:end]))
            pat = VerifyRegex("".join(parts), comment[start:end])
            match_regex(pat.expression, "")  # validate even when there are no diagnostics
            return pat, end
        parts.append(escape_literal(comment[pos:opening]))
        close = comment.find("}}", opening + 2)
        if close < 0:
            raise Skip("unterminated embedded verify regex")
        regex = comment[opening + 2:close]
        # GNU grep has extensions beyond POSIX ERE. In particular disallow
        # backreferences (our groups would change numbering), macros for
        # character classes, and special parenthesis syntax.
        if (not regex or "{{" in regex or "(?" in regex or
            re.search(r"\\[^.\^$*+?{}\[\]\\|()]", regex)):
            raise Skip("nonportable embedded verify regex")
        parts.append("(" + regex + ")")
        seen = True
        pos = close + 2


def expectations(src,text,prefixes):
    blocks=list(comments(text))
    marks={}
    for line,c in blocks:
        for name in re.findall(r"(?:/\*|//)\s*#([\w-]+)",c):
            if name in marks: raise Skip("ambiguous diagnostic marker")
            marks[name]=line
    words="|".join(re.escape(p) for p in set(prefixes))
    intro=re.compile(rf"\b(?:{words})-(no-diagnostics|error|warning|note|remark)(-re)?\b")
    pattern=re.compile(r"(?:\s*@(\S+?)(?=\s|\{\{))?(?:\s+(\d+)(\+)?|\s+(\*))?\s*\{\{")
    expected=[]; empty=False
    for line,c in blocks:
        for m in intro.finditer(c):
            kind, regex=m.groups()
            if kind=="no-diagnostics":
                empty=True; continue
            f=pattern.match(c,m.end())
            if not f:
                raise Skip("unmapped verify annotation")
            where,count,plus,star=f.groups()
            if regex:
                matcher, _ = verify_regex(c, f.end())
            else:
                end=c.find("}}",f.end())
                if end<0:
                    raise Skip("unterminated verify pattern")
                matcher=c[f.end():end].strip()
            file=str(src); exact=line
            if where:
                if where[0] in "+-" and where[1:].isdigit():
                    exact+=int(where)
                elif where.isdigit():
                    exact=int(where)
                elif where.startswith("#") and where[1:] in marks:
                    exact=marks[where[1:]]
                elif where=="*":
                    file=exact=None
                elif (loc:=re.fullmatch(r"([^:]+):(\d+|\*)",where)):
                    file=loc[1]; exact=None if loc[2]=="*" else int(loc[2])
                else:
                    raise Skip("unsupported verify location:"+where)
            lower=0 if star else int(count or 1)
            upper=None if star or plus else lower
            expected.append((file,exact,kind,lower,upper,matcher))
    if bool(expected)==empty:
        raise Skip("missing or mixed verify annotations")
    return expected

def check_diagnostics(p, expected):
    err=p.stderr.decode("utf-8","replace")
    got=[(file,int(line),k.replace("fatal ",""),msg) for file,line,k,msg in DIAG.findall(err)]
    errors=any(d[2]=="error" for d in got)
    if p.returncode!=int(errors):
        return f"unexpected exit or locationless error: {p.returncode}"
    visible=set(range(len(got)))
    missing=[]
    for f,n,k,low,high,pattern in sorted(
        expected,key=lambda item:(item[1] is None,item[0] is None,
                                  isinstance(item[-1], VerifyRegex), -len(str(item[-1])))):
        matches=[j for j in sorted(visible) if (f is None or f==got[j][0] or
                 ("/" not in f and f==Path(got[j][0]).name)) and
                 (n is None or n==got[j][1]) and k==got[j][2] and
                 (match_regex(pattern.expression, got[j][3]) if isinstance(pattern, VerifyRegex)
                  else pattern in got[j][3])]
        if len(matches)<low:
            missing.append(f"{f}:{n}: {k} {{{{{pattern}}}}} ({low-len(matches)} missing)")
        visible.difference_update(matches[:high])
    if visible:
        missing.extend(f"{got[j][0]}:{got[j][1]}: {got[j][2]}: {got[j][3]} (unexpected)" for j in sorted(visible))
    if err.strip() and not got:
        missing.append("unrecognized diagnostic output")
    # Catch a locationless error even when another well-located diagnostic exists.
    if DIAG_ERROR.search(err):
        missing.append("locationless diagnostic")
    return "\n".join(missing)

def assess(cmd, plan, tools, cwd, env, timeout):
    p=run(cmd,cwd,env,timeout,merge=plan.merge)
    if p.returncode != int(plan.negative):
        return False, f"exit {p.returncode}", (p.stderr or p.stdout)[:2400].decode("utf-8","replace")
    if plan.check:
        c=run([tools["filecheck"],*plan.check],cwd,env,timeout,p.stdout)
        return c.returncode==0, "FileCheck",c.stderr[:2400].decode("utf-8","replace")
    return True,"exit oracle",""

def execute(item, root, tools, cwd, env, timeout, inventory):
    f,line,original,requires=item
    src=root/f
    result={"file":str(f),"line":line,"run":original,"lit":requires}
    try:
        tokens=shlex.split(original)
        mode,target,lang=mode_and_target(tokens,f)
        result.update(mode=mode,target=target,language=lang,group=f.parts[2])
        if any(part in {"Inputs","debuginfo-tests","Output"} for part in f.parts):
            raise Skip("lit-support-file")
        gates(requires)
        plan=translate(tokens,src,mode,target,lang,tools)
        result.update(action=plan.action)
        if inventory:
            raise Skip("eligible-inventory-only")
        result["candidate_argv"]=plan.candidate
        result["reference_argv"]=plan.oracle+plan.verify
        if plan.verify:
            original_oracle=run([*plan.oracle,*plan.verify],cwd,env,timeout)
            if original_oracle.returncode:
                raise Skip("upstream-verify-control-not-green")
            expected=expectations(src,src.read_text(errors="replace"),plan.prefixes)
            comparable=run(plan.oracle,cwd,env,timeout)
            if check_diagnostics(comparable,expected):
                raise Skip("verify-adapter-differs-from-original")
            actual=run(plan.candidate,cwd,env,timeout)
            mismatch=check_diagnostics(actual,expected)
            result.update(status="FAIL" if mismatch else "PASS",detail=mismatch[:2400],
                          diagnostic=(actual.stderr[:1500].decode("utf-8","replace") if mismatch else ""))
        else:
            ok,reason,detail=assess(plan.oracle,plan,tools,cwd,env,timeout)
            if not ok:
                result["reference_diagnostic"]=detail
                raise Skip("upstream-control-not-green:"+reason)
            ok,reason,detail=assess(plan.candidate,plan,tools,cwd,env,timeout)
            result.update(status="PASS" if ok else "FAIL",detail=detail,reason=reason)
    except Skip as exc:
        result.update(status="SKIP", reason=str(exc))
    except sp.TimeoutExpired as exc:
        stage="candidate" if exc.cmd[0]==tools.get("aircc") else "reference"
        result.update(status="FAIL" if stage=="candidate" else "SKIP",reason=stage+"-timeout")
    except ValueError as exc:
        result.update(status="SKIP",reason="unparsed RUN or annotation:"+str(exc))
    return result

def canaries(tools,cwd,env):
    src=Path(cwd,"diagnostic-control.c")
    src.write_text("int x;\n// expected-no-diagnostics\n")
    cmd=[tools["aircc"],"-std=c23","-fsyntax-only",str(src)]
    assert not check_diagnostics(run(cmd,cwd,env,15),expectations(src,src.read_text(),["expected"]))
    src.write_text("#error diagnostic_control\n// expected-error@-1 {{diagnostic_control}}\n")
    p=run(cmd,cwd,env,15)
    assert not check_diagnostics(p,expectations(src,src.read_text(),["expected"]))
    src.write_text("#error diagnostic_control\n// expected-error@-1 {{wrong_control_same_location}}\n")
    assert check_diagnostics(p,expectations(src,src.read_text(),["expected"]))
    assert run([tools["filecheck"],str(src)],cwd,env,15,b"unexpected\n").returncode
    src.write_text("// CHECK: wanted\n")
    assert run([tools["filecheck"],str(src)],cwd,env,15,b"wanted\n").returncode==0
    assert run([tools["filecheck"],str(src)],cwd,env,15,b"not the right stream\n").returncode

def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--source-dir",required=True,type=Path)
    ap.add_argument("--aircc")
    ap.add_argument("--air-include",type=Path)
    ap.add_argument("--air-frontend",type=Path,help="native frontend binary (default: sibling airc23-fe)")
    ap.add_argument("--clang",default="clang")
    ap.add_argument("--filecheck",default="FileCheck")
    ap.add_argument("--json",required=True,type=Path)
    ap.add_argument("--jobs",type=int,default=min(8,os.cpu_count() or 1))
    ap.add_argument("--timeout",type=float,default=15)
    ap.add_argument("--inventory-only",action="store_true")
    args=ap.parse_args()
    if not args.inventory_only and (not args.aircc or not args.air_include):
        ap.error("execution requires explicit --aircc and --air-include")
    if not args.inventory_only and (sys.platform!="linux" or os.uname().machine!="x86_64"):
        ap.error("execution requires the x86-64 Linux AIR target")
    root=args.source_dir.resolve()
    fs=tracked(root)
    records=[]; c_counts=Counter(); file_runs=0; binary=0
    for f in fs:
        c_counts[f.parts[2]]+=f.suffix==".c"
        path=root/f
        if path.is_symlink() or not path.is_file(): continue
        raw=path.read_bytes()
        if b"\0" in raw:
            binary+=1; continue
        runs,gates_=directives(raw.decode("utf-8","replace"))
        file_runs+=bool(runs)
        records.extend((f,line,body,gates_) for line,body in runs)
    tools=dict(clang="clang",aircc="aircc",filecheck="FileCheck",air_include="",clang_include=""); meta={}
    with tempfile.TemporaryDirectory(prefix="air-clang-full-") as cwd:
        env={"PATH":os.environ.get("PATH","/usr/bin:/bin"),"LC_ALL":"C","TZ":"UTC"}
        # Trap host C compiler commands for candidate compilation. Both real
        # oracle tools are invoked by absolute pathname, not through the trap.
        if not args.inventory_only:
            tools.update(aircc=executable(args.aircc),clang=executable(args.clang),
                         filecheck=executable(args.filecheck),
                         air_include=str(args.air_include.resolve()))
            path=Path(tools["aircc"]).resolve()
            front=(args.air_frontend or path.with_name("airc23-fe")).resolve()
            for binary_path in (path,front):
                with binary_path.open("rb") as f:
                    if f.read(4)!=b"\x7fELF":
                        raise ValueError(f"{binary_path}: candidate must be native ELF")
            env["AIRC23_FE"]=str(front)
            meta["frontend_sha256"]=hashlib.sha256(front.read_bytes()).hexdigest()
            if not Path(tools["air_include"],"stddef.h").is_file(): raise ValueError("AIR builtin include directory required")
            meta["candidate_sha256"]=hashlib.sha256(path.read_bytes()).hexdigest()
            for k in ("clang","filecheck"):
                p=run([tools[k],"--version"],cwd,env,args.timeout)
                if p.returncode: raise ValueError("could not query "+k+" version")
                meta[k]=p.stdout.decode().splitlines()[:3]
            p=run([tools["clang"],"-dumpmachine"],cwd,env,args.timeout)
            tools["target"]=p.stdout.decode().strip()
            if p.returncode or tools["target"] not in TRIPLES:
                raise ValueError("Clang oracle is not the x86-64 Linux target")
            meta["reference_target"]=tools["target"]
            p=run([tools["clang"],"-print-resource-dir"],cwd,env,args.timeout)
            tools["clang_include"]=str(Path(p.stdout.decode().strip(),"include"))
            if p.returncode or not Path(tools["clang_include"],"stddef.h").is_file():
                raise ValueError("Clang builtin include directory not found")
            trap=Path(cwd,"no-host-compiler");trap.mkdir()
            trap_receipt=Path(cwd,"host-compiler-attempted")
            for name in FAKE_COMPILERS:
                hook=trap/name
                hook.write_text("#!/bin/sh\nprintf '%s\\n' \"$0\" >> "+shlex.quote(str(trap_receipt))+
                                "\nprintf '%s\\n' 'host C compiler fallback is forbidden' >&2\nexit 126\n")
                hook.chmod(0o755)
            # Prefix the candidate environment only; reference Clang's ELF
            # path is explicit, and no replay compiles/links/runs a program.
            env["PATH"]=str(trap)+":"+env["PATH"]
            env["AIRC23_INCLUDE"]=tools["air_include"]
            canaries(tools,cwd,env)
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            results=list(pool.map(lambda item:execute(item,root,tools,cwd,env,args.timeout,args.inventory_only),records))
        if not args.inventory_only and trap_receipt.exists():
            raise ValueError("host compiler was invoked; discard this audit's results")
    summary=Counter(r["status"] for r in results)
    reasons=Counter(r["reason"] for r in results if r["status"]=="SKIP")
    by_mode={}
    for r in results:
        if r.get("language")=="c":
            by_mode.setdefault(r["mode"],Counter())[r["status"]]+=1
    payload=dict(revision=PIN,source=str(root),tracked_files=len(fs),tracked_c=sum(c_counts.values()),
                 c_by_group={k:v for k,v in c_counts.items() if v},binary_files=binary,
                 files_with_run=file_runs,run_scripts=len(records),summary=summary,skips=reasons,
                 c_modes=by_mode,tools=meta,results=results)
    args.json.write_text(json.dumps(payload,ensure_ascii=True,indent=2)+"\n")
    print(len(fs),"tracked files;",sum(c_counts.values()),".c;",len(records),"logical RUN scripts in",file_runs,"files")
    print("PASS/FAIL/SKIP:",dict(sorted(summary.items())))
    for k,v in sorted(by_mode.items()):
        print(f"{k:16} {v.get('PASS',0):5} PASS {v.get('FAIL',0):5} FAIL {v.get('SKIP',0):5} SKIP")
    print("most common SKIPs:",reasons.most_common(12))
    print("report:",args.json)
    return bool(summary["FAIL"])

if __name__=="__main__":
    raise SystemExit(main())
