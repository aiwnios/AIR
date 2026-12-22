import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const [airc,target]=process.argv.slice(2);
if (target==='wasm64' && !WebAssembly.validate(Uint8Array.of(0,97,115,109,1,0,0,0,5,3,1,4,1)))
  process.exit(77);
const tmp=mkdtempSync(join(tmpdir(),'air-wasm-loops-'));

// No i32 locals in these inputs: the only reason to declare one is the
// dispatch PC. Inspect actual local declarations rather than scanning bytes
// for br_table (opcode values can appear in arbitrary immediates).
function hasPc(bytes) {
  let i=8;
  function uleb() {
    let v=0,shift=0,b;
    do { b=bytes[i++]; v|=(b&127)<<shift; shift+=7; } while(b&128);
    return v;
  }
  while(i<bytes.length) {
    const id=bytes[i++],size=uleb(),end=i+size;
    if(id===10) {
      assert.equal(uleb(),1); uleb(); // one body and its size
      const groups=uleb();
      for(let j=0;j<groups;j++) { uleb(); if(bytes[i++]===0x7f) return true; }
      return false;
    }
    i=end;
  }
  throw new Error('missing code section');
}

// Every visited block updates an externally observable step counter and
// rolling hash in memory. A designated block then stores through an argument
// which may trap. Taking a backedge consumes fuel so every path terminates.
function source(edges,probe) {
  const lines=['air 3','fn trace u64 u64 u64 u64'];
  let id=0;
  function v(op,a=0,b=0,aux=0,imm=0,t='u64') {
    lines.push(`${id} = ${op} ${t} ${a} ${b} 0 ${aux} ${imm}`); return id++;
  }
  const imm=x=>v('imm',0,0,0,x), arg=x=>v('arg',0,0,0,x);
  for(let k=0;k<=edges.length;k++) {
    lines.push('block '+k);
    const countPtr=imm(0),hashPtr=imm(8);
    const count=v('add',v('load',countPtr,0,8),imm(1));
    v('store',countPtr,count,8);
    const hash=v('add',v('mul',v('load',hashPtr,0,8),imm(17)),imm(k+1));
    v('store',hashPtr,hash,8);
    if(k===probe) v('store',arg(2),hash,8);
    if(k===edges.length) { lines.push('ret '+hash); break; }
    const selected=v('and',arg(0),imm(1<<k));
    let take=v('icmp',selected,imm(0),1,0,'bool');
    if(edges[k]<=k) take=v('and',take,v('icmp',count,arg(1),6,0,'bool'),0,0,'bool');
    lines.push(`jnz ${take} ${edges[k]}`);
  }
  return lines.join('\n')+'\n';
}

let runs=0;
function check(name,edges,probe,wantPc) {
  const input=join(tmp,name+'.air'),output=join(tmp,name+'.wasm');
  writeFileSync(input,source(edges,probe));
  execFileSync(airc,['emit',target,input,output]);
  const bytes=readFileSync(output);
  assert(WebAssembly.validate(bytes),name);
  assert.equal(hasPc(bytes),wantPc,name+' dispatch path');
  const {run,memory}=new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;
  const mem=new BigUint64Array(memory.buffer,0,3);
  for(let mask=0;mask<1<<edges.length;mask++) for(const fuel of [2,17])
    for(const bad of [false,true]) {
      let count=0,hash=0n,side=0n,k=0,trap=false;
      for(;;) {
        count++; hash=BigInt.asUintN(64,hash*17n+BigInt(k+1));
        if(k===probe) { if(bad) {trap=true;break;} side=hash; }
        if(k===edges.length) break;
        k=(mask&(1<<k)) && (edges[k]>k || count<fuel) ? edges[k] : k+1;
      }
      mem.fill(0n);
      const call=()=>run(BigInt(mask),BigInt(fuel),bad?65532n:16n);
      if(trap) assert.throws(call,WebAssembly.RuntimeError);
      else assert.equal(call(),BigInt.asIntN(64,hash));
      assert.deepEqual([...mem],[BigInt(count),hash,side]);
      runs++;
    }
}
try {
  // Outer and inner continues, early exits, skip-inner and skip-both.
  check('nested', [8,6,7,1,2,2,8,1],4,false);
  // Three deep, header at zero, two nested loops exit to the same successor.
  check('three', [7,6,5,2,1,0,7],3,false);
  // Two disjoint loops; jump from first into the second's header is legal.
  check('siblings', [4,4,1,6,6,4],5,false);
  // A self-loop (at 0) immediately followed by another self-loop.
  check('self', [0,1,3],1,false);
  // An edge from outside an inner interval to a non-header inside it.
  check('side', [2,5,4,1,0],2,true);
  // [0,3) and [1,4) overlap without nesting.
  check('cross', [4,4,0,1],2,true);
} finally { rmSync(tmp,{recursive:true,force:true}); }
console.log(`${target}: ${runs} structured/dispatcher return, memory, and trap cases passed`);
