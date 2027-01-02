"""Block-local CIR reaching values must not leak across a branch, call or iteration."""
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess as sp
import sys
import tempfile

if platform.machine() != "x86_64" or sys.platform != "linux" or not shutil.which("gcc"):
    sys.exit(77)
cc = str(Path(sys.argv[1]).resolve())
unit = r"""
typedef unsigned long U;
extern U bump(U *,U);
U retain_join(U n,U p) {
    U a=p, b=n, old, z=0;
    for(U j=0;j<n;j++){
        old=a;
        if((b^j)&1) a=b+7; else a=p-j;
        z += a * (a^3) + old;
        a ^= (a+1)*(a^p);
        z += (a+5)*(a^old);
        b += z ^ (a*3);
    }
    return z+a+b;
}
U retain_call(U n, U p) {
    U a=p, escaped=p^n, sum=0;
    for(U j=0;j<n;j++){
        a += j+1;
        U old=a;
        U changed=bump(&escaped,a);
        sum^=(a+changed)*(old+escaped);
        a=sum+a+changed;
    }
    return sum ^ a ^ escaped;
}
U immutable_word(U n,U p) {
    U v=p*7+3, z=17;
    while(n--){ if(z&1) z=(v*z+p)^(v-p); else z=(z*v-p)^(v+p); }
    return z;
}
U immutable_memory(U *p,U n) {
    U snapshot=*p;
    U changed=bump(p,n);
    if(n&1) return snapshot*(snapshot^7)+changed+*p;
    return snapshot+(snapshot^changed)+*p;
}
U escaped_only(U p) {
    U x=p;
    U before=x;
    U y=bump(&x,p^5);
    return before+3*x+y;
}
U volatile_guard(U p) { volatile U a=p; a+=3; return a+a; }
"""
driver = r"""
#include <stdio.h>
typedef unsigned long U;
extern U retain_join(U,U),retain_call(U,U),immutable_word(U,U),immutable_memory(U*,U),escaped_only(U),volatile_guard(U);
U bump(U *p,U a){ *p=(*p*7)^a; return *p+13; }
int main(void){
    U s=19;
    for(U j=0;j<256;j++){
        s=s*1664525+1013904223;
        U t=s;
        printf("%lu %lu %lu %lu %lu %lu\n",retain_join(j%23,s),retain_call(j%17,s),immutable_word(j%11,s),immutable_memory(&t,j),
               escaped_only(s),volatile_guard(s));
    }
}
"""

with tempfile.TemporaryDirectory() as temp:
    d = Path(temp)
    (d/"unit.c").write_text(unit)
    (d/"driver.c").write_text(driver)
    def run(*args, env=None):
        return sp.run(args, cwd=d, env=env, check=True, capture_output=True, timeout=90)
    run("gcc","-O2","unit.c","driver.c","-o","oracle")
    oracle = run("./oracle").stdout
    # Retain-values measures VGET elimination on the slot importer. The
    # direct importer should have no such traffic in the first place.
    def build(level, *args, direct=False):
        env = dict(os.environ, AIR_SHARED_CIR_TRACE="1", AIR_DIRECT_SSA=str(int(direct)),
                   AIR_DIRECT_SSA_TRACE=str(int(direct)))
        proc = run(cc,level,*args,"-c","unit.c","-o","unit.o",env=env)
        if direct:
            for name in ("retain_join", "retain_call", "immutable_word", "immutable_memory"):
                phis = r"\d+" if name == "immutable_memory" else r"[1-9]\d*"
                assert re.search(rf"direct-ssa {name} blocks=\d+ vals=\d+ phis={phis} "
                                 r"edge_args=\d+ nvars=0 vget=0 vset=0", proc.stderr.decode()), proc.stderr
        counts = {}
        pat = r"retain-values (\w+) enabled=(\d+) retained=(\d+) vget=(\d+) vset=(\d+) vars=(\d+) nv=(\d+) exports_retained=(\d+)"
        for name,*nums in re.findall(pat,proc.stderr.decode()):
            counts[name] = tuple(map(int,nums))
        return (d/"unit.o").read_bytes(),counts
    plain,old = build("-O3")
    heavy,new = build("-O3-aggressive")
    assert old and new and not any(r[0] for r in old.values())
    for name in ("retain_join","retain_call"):
        gate,hits,reads,writes,slots,values,exports = new[name]
        assert gate and hits and old[name][2]-reads == hits+exports, (name,old[name],new[name])
        assert (writes,slots) == old[name][3:5] and old[name][5]-values == hits+exports
    assert new["immutable_word"][-1] > 0, new
    assert not new["volatile_guard"][0] and not new["escaped_only"][1], new
    # Independent vetoes, including last-one-wins and no accidental promotion
    # at ordinary -O3 even when both positive spellings are supplied.
    no_private="--no-air-retain-values"
    no_export="--no-air-retain-exports"
    orig,c=build("-O3-aggressive",no_private,no_export)
    assert orig==plain and not any(x[1] or x[-1] for x in c.values()), c
    _,c=build("-O3-aggressive",no_private)
    assert not any(x[1] for x in c.values()) and c["immutable_word"][-1]>0, c
    _,c=build("-O3-aggressive",no_export)
    assert not any(x[-1] for x in c.values()) and c["retain_join"][1]>0, c
    assert build("-O3-aggressive",no_private,"--air-retain-values")[0]==heavy
    assert build("-O3","--air-retain-values","--air-retain-exports")[0]==plain
    alias,other = build("--air-tier3")
    assert heavy == alias and other == new
    for level in ("-O2","-O3","-O3-aggressive","--air-tier3"):
        for direct in (False, True):
            build(level, direct=direct)
            run("gcc","-no-pie","unit.o","driver.c","-o","native")
            assert run("./native").stdout == oracle, (level, direct)
    for level,extra in (("-O0",()),("-O2",()),("-O3-aggressive",("-g",)),
                        ("-O3-aggressive",("-fprofile-generate=hold.prof",)),
                        ("-O3-aggressive",("--air-schedule=fast",)),
                        ("-O3-aggressive",("-O3",))):
        _,counts = build(level,*extra)
        assert counts and not any(r[0] for r in counts.values()), (level,extra,counts)
    # Per-TU negative objects: successful unrelated functions cannot mask a
    # change in an escaped or qualified object's loads/stores.
    controls = (
        "extern U bump(U*,U); U g(U p){U x=p;U old=x;U y=bump(&x,p);return y+x+old;}",
        "U g(U p){volatile U x=p;if(p&1)x+=3;return x*x+p;}",
        "U g(U p){unsigned char x=p;for(unsigned i=0;i<7;i++)x+=x*x;return x;}",
        "U g(U p){_Atomic(U) x=p;return x+x;}",
    )
    for src in controls:
        (d/"unit.c").write_text("typedef unsigned long U;"+src)
        off,_=build("-O3")
        on,counts=build("-O3-aggressive")
        assert on == off and counts["g"][1] == 0, (src,counts)

    for name in ("retain_join", "retain_call", "immutable_word", "immutable_memory"):
        print(f"{name}: private={new[name][1]} exports={new[name][-1]} "
              f"VGET={old[name][2]}->{new[name][2]} raw AIR={old[name][5]}->{new[name][5]}")
