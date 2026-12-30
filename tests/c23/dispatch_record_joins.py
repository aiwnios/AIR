"""Private record snapshots across CFG joins and computed goto edges."""
from pathlib import Path
import tempfile
import subprocess as sp
import sys
import os
import re

cc = Path(sys.argv[1]).resolve()
host = sys.argv[2] if len(sys.argv) > 2 else "gcc"


def make(name, negative=""):
    parts = [
        f"unsigned long {name}(const unsigned char *p,W *input,unsigned k) {{",
        "unsigned long acc=1;",
        "static const void *const table[32]={" +
        ",".join(f"&&L{i}" for i in range(32)) + "};",
        "goto *table[*p++ & 31];",
        "L0: return acc;",
    ]
    for i in range(1, 32):
        parts += [f"L{i}: {{", " W a;"]
        if negative == "bypass":
            # Never execute the uninitialized arm, but its edge must veto proof.
            parts += [f" if (k&1) a=*input; else if(k&2) a.v=acc+{i};"]
        else:
            parts += [f" if (k&{1 << (i % 4)}) a=*input; else a.v=acc+{i};"]
        if negative == "escape":
            parts += [" touch(&a);"]
        if negative == "partial":
            parts += [" *(unsigned char *)&a.v=(unsigned char)k;"]
        parts += [
            " acc+=take(a,k);",
            " k=(unsigned)(k*33+acc)|1u;",
            " goto *table[*p++ & 31];",
            "}",
        ]
    return "\n".join(parts + ["}"])


head = """typedef struct { unsigned long v; } W;
extern unsigned long take(W,unsigned);
extern void touch(W*);
"""
driver = head + r'''#include <stdio.h>
extern unsigned long positive(const unsigned char *,W *,unsigned);
extern unsigned long negative(const unsigned char *,W *,unsigned);
extern unsigned long bypass(const unsigned char *,W *,unsigned);
extern unsigned long partial(const unsigned char *,W *,unsigned);
unsigned long take(W a,unsigned k){return a.v*33+(k^123u);}
void touch(W *a){a->v^=1337ul;}
int main(void){
    unsigned long r=0; W a={17}; unsigned char code[256];
    for(int i=0;i<255;i++)code[i]=1+i%31;
    code[255]=0;
    for(unsigned k=0;k<256;k++){
        r+=positive(code,&a,k)^negative(code,&a,k);
        r^=bypass(code,&a,k|1)+partial(code,&a,k);
        a.v+=r;
    }
    printf("%016lx\n",r);
}
'''
with tempfile.TemporaryDirectory() as td:
    d = Path(td)
    (d / "main.c").write_text(driver)
    (d / "unit.c").write_text(head + "\n".join((
        make("positive"), make("negative", "escape"),
        make("bypass", "bypass"), make("partial", "partial"),
    )))

    def run(*cmd):
        return sp.check_output(cmd, cwd=d, stderr=sp.PIPE, text=True)

    run(host, "-O2", "main.c", "unit.c", "-o", "ref")
    want = run("./ref")
    for opt in ("-O2", "-O3"):
        for dbg in (["-g", "-fno-omit-frame-pointer"], []):
            env = dict(os.environ)
            env.pop("AIR_REGWORD_JOIN_TRIAL", None)
            env.pop("AIR_REGWORD_JOIN_TRACE", None)
            off_text = {}
            for on in (False, True):
                if on:
                    env.update(AIR_REGWORD_JOIN_TRIAL="1", AIR_REGWORD_JOIN_TRACE="1")
                p = sp.run([str(cc), opt, *dbg, "-fverbose-asm", "-S", "unit.c",
                            "-o", "unit.s"], cwd=d, env=env, capture_output=True,
                           text=True, check=True)
                asm = (d / "unit.s").read_text()
                stats = dict((n, int(v)) for n, v in re.findall(
                    r"AIR private record snapshots (\w+): (\d+)", asm))
                # Rena's preexisting zero-initialized join fallback already
                # promotes positive and bypass in this fixture, even OFF.
                # Snapshot count cannot distinguish that path from the new
                # must-initialize proof. Keep the baseline shape checks and
                # independently attribute each proof trace below.
                assert stats.get("positive") == 31 and stats.get("bypass") == 31, stats
                assert "negative" not in stats, stats
                if dbg:
                    assert "partial" not in stats, stats
                else:
                    assert stats.get("partial") == 31, stats
                hits = re.findall(r"regword join candidates=(\d+) accepted=(\d+)", p.stderr)
                assert sorted(hits) == ([("31", "0"), ("31", "31")] if on else []), hits

                # Isolate each function since the trace has no symbol name.
                # Proof must succeed only for positive; escape, partial and
                # bypass cannot enter it (or must explicitly reject bypass).
                # Rejected inputs must also retain their original machine
                # text. The positive proof can eliminate an initialization
                # already removed by later SSA, so byte change is not required.
                for name, kind in (("positive", ""), ("negative", "escape"),
                                   ("bypass", "bypass"), ("partial", "partial")):
                    (d / "single.c").write_text(head + make(name, kind))
                    q = sp.run([str(cc), opt, *dbg, "-fverbose-asm", "-S",
                                "single.c", "-o", "single.s"], cwd=d, env=env,
                               capture_output=True, text=True, check=True)
                    trace = re.findall(r"regword join candidates=(\d+) accepted=(\d+)", q.stderr)
                    expect = ([("31", "31")] if name == "positive" else
                              [("31", "0")] if name == "bypass" else [])
                    assert trace == (expect if on else []), (opt, dbg, on, name, trace)
                    run(host, "-c", "single.s", "-o", "single.o")
                    run("objcopy", "-O", "binary", "--only-section=.text", "single.o", "single.bin")
                    text = (d / "single.bin").read_bytes()
                    assert text, (opt, dbg, on, name)
                    if not on:
                        off_text[name] = text
                    elif name != "positive":
                        assert text == off_text[name], (opt, dbg, name)
                run(host, "main.c", "unit.s", "-o", "test")
                assert run("./test") == want, (opt, dbg, on)
    print("Record join proof, capture, partial stores, bypass and GCC oracle:", want.strip())
