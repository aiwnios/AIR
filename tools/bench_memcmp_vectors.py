#!/usr/bin/env python3
"""Compare the emitted fixed-size equality reduction, excluding compilation.
Linux x64 with AVX2+OS YMM support; Node with memory64. Example:
  taskset -c 2 python3 tools/bench_memcmp_vectors.py ./before/airc ./after/airc
The loop, address calculations and checksum all run in the generated code.
"""
import ctypes
import json
import platform
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

def source(n, feature):
    return f"""air 3
fn f u64 u64 u64 u64
{feature}
slot u64
slot u64
slot u64
slot u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = arg u64 0 0 0 0 2
3 = vset u64 0 0 0 0 2
4 = vset u64 1 0 0 0 3
5 = vset u64 2 0 0 0 0
6 = imm u64 0 0 0 0 0
7 = vset u64 6 0 0 0 1
jmp 1
block 1
8 = vget u64 0 0 0 0 0
9 = imm u64 0 0 0 0 4095
10 = and u64 8 9 0 0 0
11 = vget u64 0 0 0 0 2
12 = add u64 10 11 0 0 0
13 = vget u64 0 0 0 0 3
14 = add u64 10 13 0 0 0
15 = memcmp_small u64 12 14 0 0 {n}
16 = vget u64 0 0 0 0 1
17 = add u64 15 16 0 0 0
18 = vset u64 17 0 0 0 1
19 = imm u64 0 0 0 0 1
20 = sub u64 8 19 0 0 0
21 = vset u64 20 0 0 0 0
jnz 20 1
block 2
22 = vget u64 0 0 0 0 1
ret 22
"""

def capture(cmd, **kwargs):
    return subprocess.check_output(cmd, text=True, **kwargs)

def measured(fn):
    start = time.perf_counter_ns()
    chk = fn()
    return (time.perf_counter_ns()-start)/1e6, chk

def run(root, tools):
    rounds, calls = 9, 524288
    for target,feature in [('x64-sysv','feature avx2'),('wasm64','feature simd128')]:
        for n in [32,63,64,127,128]:
            # Number of windows covering at least one mismatching byte.
            expected = (calls//4096) * sum((-j)%251<n for j in range(4096))
            for i,compiler in enumerate(tools):
                (root/f"f{i}.bin").unlink(missing_ok=True)
                (root/'f.air').write_text(source(n, feature if i else ''))
                subprocess.run([compiler,'emit',target,'f.air',f'f{i}.bin'],cwd=root,check=True)
            if target == 'x64-sysv':
                # Build a shared object from the two raw functions with no host optimizer.
                asm=''.join(f'.balign 64\n.globl f{i}\nf{i}:\n.incbin "f{i}.bin"\n' for i in [0,1])
                (root/'f.S').write_text('.text\n'+asm+'.section .note.GNU-stack,"",@progbits\n')
                so=root/f'f{n}.so'
                subprocess.run(['cc','-shared','-nostdlib','f.S','-o',so],cwd=root,check=True)
                lib=ctypes.CDLL(str(so)); cword=ctypes.c_uint64
                array=(ctypes.c_ubyte*8192)(); other=(ctypes.c_ubyte*8192)()
                for j in range(8192):
                    array[j]=j*13%256
                    other[j]=array[j]^(j%251==0)
                data=[[],[]]
                for i in range(-2,rounds):
                    ck=[]
                    for v in ([0,1] if i%2==0 else [1,0]):
                        f=getattr(lib,'f'+str(v)); f.argtypes=[ctypes.c_void_p,ctypes.c_void_p,cword]; f.restype=cword
                        t,count=measured(lambda:f(array,other,calls))
                        ck.append(count)
                        if i>=0: data[v].append(t)
                    assert ck == [expected, expected], (ck, expected)
            else:
                js="""const fs=require('fs');const a=[0,1].map(i=>new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync('f'+i+'.bin'))).exports);
                for(const e of a){const b=new Uint8Array(e.memory.buffer);for(let j=0;j<8192;j++){b[j]=j*13;b[16384+j]=b[j]^(j%251===0);}}
                const data=[[],[]]; const calls=BigInt(process.argv[2]);
                for(let r=-15;r<Number(process.argv[3]);r++){let c;for(const i of (r%2===0?[0,1]:[1,0])){
                  const t=process.hrtime.bigint(),q=a[i].run(0n,16384n,calls),d=Number(process.hrtime.bigint()-t)/1e6;
                  if(q!==BigInt(process.argv[4])||(c!==undefined&&q!==c))throw Error('checksum');c=q;if(r>=0)data[i].push(d);}}
                console.log(JSON.stringify(data));"""
                (root/'bench.cjs').write_text(js)
                data=json.loads(capture(['node','--no-wasm-lazy-compilation','bench.cjs',str(calls),str(rounds),str(expected)],cwd=root))
            a,b=map(statistics.median,data)
            wins=sum(y<x for x,y in zip(*data))
            print(f'{target:9} n={n:3} {a:.3f} -> {b:.3f} ms  {(b/a-1)*100:+.1f}%  {wins}/{rounds}',flush=True)

if __name__=='__main__':
    if len(sys.argv)!=3: raise SystemExit(__doc__)
    if platform.machine() != "x86_64" or "avx2" not in Path("/proc/cpuinfo").read_text().split():
        raise SystemExit("The native timing requires Linux x86-64 with AVX2 enabled")
    with tempfile.TemporaryDirectory() as d:
        run(Path(d), [str(Path(a).resolve()) for a in sys.argv[1:]])
