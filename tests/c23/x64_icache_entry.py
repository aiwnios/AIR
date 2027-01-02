#!/usr/bin/env python3
"""Verify C ELF entry contracts and actual hot-header addresses after linking."""
from pathlib import Path
import os, re, subprocess as sp, sys, tempfile
cc=str(Path(sys.argv[1]).resolve())
host=os.environ.get('HOST_CC','cc')
src=r'''
/* Fuel bounds every edge, including the two self loops. The physical header
   following an unconditional jump exercises real alignment padding. The
   mix of short and long immediates places a hot header just before a
   16-byte boundary under both direct SSA and slot lowering. */
unsigned walk(unsigned n, const unsigned *p, unsigned x) {
L0: if (!n--) return x;
    x ^= x >> 14; x += 128; x ^= 256; x += 1024; x ^= 129; x += 257; x ^= 130; x += 258; x ^= 131;
    x ^= 27; x += 169; x ^= 27; x += 169; if (x & 4) goto L1; goto L3;
L1: if (!n--) return x + 1;
    x ^= x >> 12; if (x & 32) goto L1; goto L2;
L2: if (!n--) return x + 2;
    x += p[(n + 15) & 63]; if (x & 4) goto L3; goto L2;
L3: if (!n--) return x + 3;
    x = x * 33u + 235u; if (x & 1) goto L3; goto L1;
}
/* Its ordinary loop entry is a fallthrough, not a free place for NOPs. */
unsigned through(unsigned n, const unsigned *p, unsigned x) {
  unsigned y=0;
  for (unsigned i=0;i<n;++i) {
    y += p[i & 63] ^ x;
    if (y & 4) x += 17; else x ^= y;
  }
  return x ^ y;
}
'''
names=['walk','through']
def run(*a,env=None):
    return sp.check_output(a,env=env,text=True)
def symbols(exe):
    return {f:(int(a,16),int(b,16))for a,b,f in re.findall(
        r'^([0-9a-f]+)\s+([0-9a-f]+)\s+[tT]\s+(\w+)$',run('nm','-S',exe),re.M)}
def pads(exe,f,start,size):
    rows=[]
    for line in run('objdump','-d','-w','--disassemble='+f,exe).splitlines():
        bits=line.split('\t')
        if len(bits)<3:continue
        pos=bits[0].strip().rstrip(':')
        if not re.fullmatch('[0-9a-f]+',pos):continue
        at=int(pos,16)
        if start<=at<start+size:rows.append((at,bits[2].strip()))
    def isnop(op):return op.split()[0].startswith('nop')or bool(re.match(r'xchg\s+%ax,%ax',op))
    out=[];i=0
    while i<len(rows):
        if not isnop(rows[i][1]):i+=1;continue
        j=i+1
        while j<len(rows)and isnop(rows[j][1]):j+=1
        assert i>0 and j<len(rows),(f,rows[i:j])
        out.append((rows[j][0],rows[j][0]-rows[i][0],rows[i-1][1]));i=j
    return out
with tempfile.TemporaryDirectory() as td:
    t=Path(td);c=t/'p.c';c.write_text(src);ref=t/'ref.o';h=t/'main.c'
    run(host,'-O2',*['-D'+n+'='+n+'_ref' for n in names],'-c',c,'-o',ref)
    declarations='\n'.join('extern unsigned '+f+'(unsigned,const unsigned*,unsigned);' for n in names for f in (n,n+'_ref'))
    checks='\n'.join('if('+n+'(i%61,p,s)!='+n+'_ref(i%61,p,s))return 1;'for n in names)
    h.write_text(declarations+'\nint main(void){unsigned p[64],s=7;for(unsigned i=0;i<64;i++)p[i]=s=s*33u+i;for(unsigned i=0;i<4096;i++){s=s*1664525u+1013904223u;'+checks+'}return 0;}')
    env=dict(os.environ)
    env.pop('AIR_X64_ICACHE_ALIGN',None);env.pop('AIR_X64_ICACHE_PAD',None)
    def obj_bytes(*flags,environment=env):
        obj=t/'policy.o';run(cc,*flags,'-c',c,'-o',obj,env=environment);return obj.read_bytes()
    align='--air-x64-icache-align=';pad='--air-x64-icache-pad='
    tune=[align+'16',pad+'64'];plain=['-O2','-falign-functions=16'];active=[*plain,'--air-icache-layout']
    assert obj_bytes(*plain)==obj_bytes(*plain,*tune)
    normal=['-O3','-falign-functions=16',*tune]
    assert obj_bytes(*normal)==obj_bytes(*normal,'--air-icache-layout')
    disabled=obj_bytes(*normal,'--no-air-icache-layout')
    assert obj_bytes(*normal)!=disabled, 'fixture must exercise actual default layout'
    assert obj_bytes(*normal,'--air-icache-layout','--no-air-icache-layout')==disabled
    assert obj_bytes(*normal,'--no-air-icache-layout','--air-icache-layout')==obj_bytes(*normal)
    fast=[*normal,'--air-schedule=fast']
    assert obj_bytes(*fast)==obj_bytes(*fast,'--no-air-icache-layout')
    # The native O3 default cannot affect another target.
    arm=['--target=aarch64-linux-gnu','-ffreestanding','-O3']
    assert obj_bytes(*arm)==obj_bytes(*arm,'--no-air-icache-layout')
    # Opaque asm and explicit switches not admitted by the implicit
    # planner must retain the old placement path, not change fallback
    # code merely because the unrequested O3 layout declined them.
    skip=t/'declined.c'
    skip.write_text(r'''unsigned asm_path(unsigned x) {
        __asm__ volatile("nop");
        if (__builtin_expect((x & 1u) != 0, 0)) return x ^ 42u;
        return x + ((x & 2u) ? 3u : 7u);
    }
    extern unsigned effect(unsigned, unsigned);
    unsigned switched(unsigned n, unsigned x) { switch (n) {
    ''' + '\n'.join(f'case {i}: return effect(n, x ^ {3*i+5}u);' for i in range(73)) +
        '\n default: return x; } }\n')
    skip_out=t/'declined.o'
    def skip_bytes(*flags):
        run(cc,'-O3','--air-source-heat-hints',*flags,'-c',skip,'-o',skip_out,env=env)
        return skip_out.read_bytes()
    assert skip_bytes()==skip_bytes('--no-air-icache-layout')
    assert obj_bytes(*active,align+'64',pad+'0')==obj_bytes(*active)
    assert obj_bytes(*active,align+'0')==obj_bytes(*active,align+'8')
    assert obj_bytes(*active,align+'17')==obj_bytes(*active,align+'32')
    assert obj_bytes(*active,align+'33')==obj_bytes(*active,align+'64')
    assert obj_bytes(*active,align+'4096',pad+'999')==obj_bytes(*active,align+'64',pad+'64')
    assert obj_bytes(*active,align+'8',pad+'0',*tune)==obj_bytes(*active,*tune)
    assert obj_bytes(*active,*tune)!=obj_bytes(*active,align+'8')
    assert obj_bytes(*active)==obj_bytes(*active,environment=dict(env,AIR_X64_ICACHE_ALIGN='8',AIR_X64_ICACHE_PAD='64'))
    for invalid in [align+'-1',align+'16junk',align+'',pad+'+5',pad+'0x10',pad+' 4',pad+'4 ']:
        cp=sp.run([cc,'-c',invalid,c,'-o',t/'invalid.o'],capture_output=True)
        assert cp.returncode and b'invalid I-cache byte count' in cp.stderr,invalid
    # Tuning the x64 backend is inert on other native/serialized targets.
    for target in ('aarch64-linux-gnu','riscv64-linux-gnu','wasm32-wasi'):
        flags=['--target='+target,'-ffreestanding','-O2']
        assert obj_bytes(*flags)==obj_bytes(*flags,*tune),target
    seen={};entries=0
    for g in (1,8,16,32,64):
        flags=['-O2','--air-icache-layout','-falign-functions='+str(g)]
        asm=run(cc,*flags,'--air-opt-stats','-S',c,'-o','/dev/stdout',env=env)
        rows={f:(int(a),int(b)) for f,a,b in re.findall(r'# AIR icache (\w+): [^\n]*?aligned=(\d+) pad_bytes=(\d+)',asm)}
        obj=t/'probe.o';run(cc,*flags,'-c',c,'-o',obj,env=env)
        if g<16:
            assert all(not a and not b for a,b in rows.values()),(g,rows)
        # 16-B phases exercise all four allowable linked residues.
        for phase in (range(0,64,g) if g>=16 else (0,)):
            pre=t/'prefix.s';po=t/'prefix.o';exe=t/'run'
            pre.write_text('.text\n.p2align 6\n.fill '+str(64+phase)+',1,0x90\n.section .note.GNU-stack,"",@progbits\n')
            run(host,'-c',pre,'-o',po);run(host,'-no-pie',po,obj,ref,h,'-o',exe)
            sy=symbols(exe)
            assert sy[names[0]][0]%64==phase,(g,phase,sy[names[0]])
            for f in names:
                start,size=sy[f];observed=pads(exe,f,start,size)
                assert rows[f]==(len(observed),sum(x[1] for x in observed)),(f,rows[f],observed)
                for header,n,prev in observed:
                    assert header%g==0 and n<=g//2 and (prev.startswith('jmp')or prev.startswith('ret')or prev.startswith('ud2')),(g,f,header,n,prev)
                entries+=len(observed)
            run(exe)
        seen[g]=sum(v[0]for v in rows.values())
    assert seen[16]>0 and entries>0,seen
    print('linked phase and reference execution checks:',seen,entries)
