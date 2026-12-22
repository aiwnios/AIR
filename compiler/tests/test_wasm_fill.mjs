import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { readFileSync, writeFileSync, mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

if (!WebAssembly.validate(Uint8Array.of(0,97,115,109,1,0,0,0,5,3,1,4,1))) process.exit(77);
const tmp=mkdtempSync(join(tmpdir(),'air-wasm-fill-'));
const [airc,bench]=process.argv.slice(2);
const value=0x6ab49e530fad2987n, page=65536;
function source(width,feature,mode) {
  return `air 3
fn f u64 u64 u64 u64
${feature?'feature simd128':''}
slot u64
slot u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = vset u64 0 0 0 0 0
3 = vset u64 1 0 0 0 1
next
block 1
4 = vget u64 0 0 0 0 1
5 = imm u64 0 0 0 0 0
6 = icmp bool 4 5 0 ${mode==='signed'?3:0} 0
jnz 6 3
block 2
7 = vget u64 0 0 0 0 0
8 = ${mode==='vary'?'vget u64 0 0 0 0 1':'arg u64 0 0 0 0 2'}
9 = store u64 7 8 0 ${width} 0
10 = imm u64 0 0 0 0 ${mode==='stride'?width*2:width}
11 = add u64 7 10 0 0 0
12 = vset u64 11 0 0 0 0
13 = vget u64 0 0 0 0 1
14 = imm u64 0 0 0 0 1
15 = sub u64 13 14 0 0 0
16 = vset u64 15 0 0 0 1
jmp 1
block 3
17 = vget u64 0 0 0 0 0
${mode==='shared'?'18 = imm u64 0 0 0 0 0\n19 = atomic_rmw u64 18 18 0 4 0':''}
ret 17
`;
}
function emit(width,feature,mode='eq',target='wasm64') {
  writeFileSync(join(tmp,'f.air'),source(width,feature,mode));
  rmSync(join(tmp,'f.wasm'),{force:true});
  execFileSync(airc,['emit',target,join(tmp,'f.air'),join(tmp,'f.wasm')]);
  const bytes=readFileSync(join(tmp,'f.wasm'));
  // Cross-check the chosen path without requiring an external disassembler.
  // This fixture has no arbitrary byte payload that could contain this pattern.
  const splatStore=Buffer.from(width===1?[0xfc,11,0]:[0xfd,15+Math.log2(width),0xfd,11,0,0]);
  assert.equal(bytes.includes(splatStore),feature && ['eq','signed'].includes(mode) && target==='wasm64',
               'unexpected path for '+[width,feature,mode,target]);
  return new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;
}
const timings=[];
const median=a=>[...a].sort((a,b)=>a-b)[Math.floor(a.length/2)];
function timePair(scalar,vector,w) {
  // 1920x1080 contiguous surface, followed by a variable scalar tail.
  const count=1920*1080+3, start=3;
  const pairs=[[],[]], ex=[scalar,vector], reps=12;
  for(const a of ex){a.memory.grow(BigInt(Math.ceil((start+count*w)/page)));new Uint8Array(a.memory.buffer).fill(0);}
  for(let r=-6;r<15;r++) for(const t of r%2?[1,0]:[0,1]){
    const a=ex[t], begin=process.hrtime.bigint();
    for(let i=0;i<reps;i++)a.run(BigInt(start),BigInt(count),value^BigInt(i));
    const elapsed=Number(process.hrtime.bigint()-begin)/1e6;
    if(r>=0)pairs[t].push(elapsed);
    const mem=new Uint8Array(a.memory.buffer);
    assert.equal(mem[start+(count-1)*w],Number((value^BigInt(reps-1))&255n));
  }
  assert.deepEqual(new Uint8Array(ex[0].memory.buffer),new Uint8Array(ex[1].memory.buffer));
  const [a,b]=pairs.map(median);
  timings.push({width:w,scalar_ms:a,fast_ms:b,speedup:a/b,wins:pairs[1].filter((v,i)=>v<pairs[0][i]).length,pairs:15});
}
try {
  for(const w of [1,2,4,8]){
    const scalar=emit(w,false), vector=emit(w,true);
    const e=vector, data=new Uint8Array(e.memory.buffer);
    const check=(addr,count,mode='eq')=>{
      data.fill(0x5a); const expected=Buffer.alloc(page,0x5a);
      const n=mode==='signed'&&count<0n?0n:BigInt.asUintN(64,count);
      let p=BigInt.asUintN(64,addr), trap=false;
      for(let i=0n;i<n;i++){
        if(p>BigInt(page-w)){trap=true;break;}
        for(let j=0;j<w;j++)expected[Number(p)+j]=Number((value>>BigInt(j*8))&255n);
        p+=BigInt(w);
      }
      if(trap) assert.throws(()=>e.run(addr,count,value),WebAssembly.RuntimeError);
      else assert.equal(e.run(addr,count,value),BigInt.asIntN(64,p));
      assert.deepEqual(Buffer.from(data),expected);
    };
    for(let n=0;n<=32;n++) for(const p of [13, page-n*w, page-n*w+1])
      check(BigInt(p),BigInt(n));
    check(-1n,32n);check(-1n,0n);
    // Huge lengths near memory end exercise overflow-safe bounds/fallback.
    check(BigInt(page-3*w),1n<<62n);check(BigInt(page-5*w),-1n);
    const signed=emit(w,true,'signed');
    assert.equal(signed.run(15n,-1n,value),15n); assert.equal(signed.run(15n,19n,value),15n+BigInt(19*w));
    for(const mode of ['stride','vary','shared']){
      const s=emit(w,true,mode);
      assert.equal(s.run(11n,31n,value),11n+31n*BigInt(w*(mode==='stride'?2:1)));
    }
    emit(w,true,'eq','wasm32');
    if(bench==='--bench')timePair(scalar,vector,w);
  }
  console.log(bench==='--bench'?JSON.stringify(timings):'memory64 counted fills: scalar equivalence, partial traps, tails and exclusions passed');
}finally{rmSync(tmp,{recursive:true,force:true});}
