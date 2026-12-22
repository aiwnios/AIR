import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const [airc, loop, emitPoll] = process.argv.slice(2);
let memory, table;
try {
  memory=new WebAssembly.Memory({address:'i64',initial:1n,maximum:131072n,shared:true});
  table=new WebAssembly.Table({address:'i64',initial:1n,element:'anyfunc'});
} catch {
  console.log('SKIP: this Node does not support shared memory64 and table64');
  process.exit(77);
}
const dir=mkdtempSync(join(tmpdir(),'air-wasm-aux-'));
const scratch=new WebAssembly.Memory({initial:1,maximum:1});
const indices=new Uint32Array(scratch.buffer);
let sequence=0, cell=0n;
function run(fn,...args) { return fn(...args,...Array(16-args.length).fill(0n)); }
const bits=new DataView(new ArrayBuffer(8));
function toWord(f) { bits.setFloat64(0,f,true); return bits.getBigInt64(0,true); }
function fromWord(w) { bits.setBigInt64(0,w,true); return bits.getFloat64(0,true); }
function compile(source,existing=false) {
  const name=join(dir,String(sequence++));
  const input=existing?source:name+'.air';
  if (!existing) writeFileSync(input,source);
  execFileSync(airc,['emit','wasm64-aux',input,name]);
  return new WebAssembly.Module(readFileSync(name));
}
function link(module,idx) {
  const env={memory,__aiwn_frame_cell:()=>cell,__indirect_function_table:table,__aiwn_scratch:scratch,
    __aiwn_table_index:new WebAssembly.Global({value:'i32',mutable:false},idx)};
  return new WebAssembly.Instance(module,{env}).exports;
}
try {
  const sum=compile(loop,true);
  const read=compile(`air 3
fn f u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = load u64 0 0 0 8 0
ret 1
`);
  const dispatch=compile(`air 3
fn f u64 u64 u64
callarg 1 0
call 0 1 0 0 0 0 0 -1 0 0
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = call u64 0 0 0 0 0
ret 2
`);
  const caller=link(dispatch,8);
  assert.equal(table.length,9n);
  assert.equal(indices[0],8);
  assert.equal(table.get(6n),null);
  assert.throws(() => run(caller.run,6n,1n),WebAssembly.RuntimeError);
  const callee=link(sum,6);
  assert.equal(indices[0],6);
  assert.equal(run(callee.run,10n),55n);
  assert.equal(run(table.get(8n),6n,10n),55n);
  assert.throws(() => link(sum,8),WebAssembly.RuntimeError);
  assert.equal(indices[0],6);
  assert.equal(run(table.get(8n),6n,10n),55n);
  link(read,9);
  new DataView(memory.buffer).setBigUint64(3,0xfedcba9876543210n,true);
  assert.equal(BigInt.asUintN(64,run(caller.run,9n,3n)),0xfedcba9876543210n);
  assert.equal(indices[0],9);
  assert.throws(() => run(caller.run,9n,0x100000003n),WebAssembly.RuntimeError);
  const floatAdd=compile(`air 3
fn f f64 f64 f64
block 0
0 = arg f64 0 0 0 0 0
1 = arg f64 0 0 0 0 1
2 = fadd f64 0 1 0 0 0
ret 2
`);
  const floatCall=compile(`air 3
fn f f64 u64 f64 f64
callarg 1 1
callarg 2 1
call 0 2 1 0 0 0 0 -1 0 0
block 0
0 = arg u64 0 0 0 0 0
1 = arg f64 0 0 0 0 1
2 = arg f64 0 0 0 0 2
3 = call f64 0 0 0 0 0
ret 3
`);
  link(floatAdd,10);
  const wrapped=link(floatCall,11);
  assert.equal(fromWord(run(wrapped.run,10n,toWord(2.5),toWord(-0.25))),2.25);

  const data=join(dir,'data.air');
  writeFileSync(data,`air 3
fn f u64
block 0
0 = data_addr u64 0 0 0 37 -4
1 = load u64 0 0 0 8 0
ret 1
`);
  const dst=data+'.wasm', side=data+'.rel';
  execFileSync(airc,['emit-reloc','wasm64-aux',data,dst,side]);
  const r=readFileSync(side,'utf8').trim().split('\n');
  assert.equal(r[0],'air-relocs 1 wasm64-aux');
  const [kind,site,id,addend,count]=r[1].split(' ');
  assert.equal(kind,'wasm-i64-leb');
  assert.equal(id,'37');
  assert.equal(count,'10');
  const patched=readFileSync(dst);
  const target=307n+BigInt(addend);
  assert.equal(target,303n);
  new DataView(memory.buffer).setBigUint64(Number(target),0x0123456789abcdefn,true);
  let x=target;
  for (let j=0;j<10;j++) {
    patched[Number(site)+j]=Number(x&127n)|(j<9?128:0);
    x>>=7n;
  }
  const rel=link(new WebAssembly.Module(patched),12);
  assert.equal(run(rel.run),0x0123456789abcdefn);

  const framed=compile(`air 3
fn f u64 u64 u64
frame 16 0 0
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = frame_addr u64 0 0 0 0 -8
3 = store u64 2 0 0 8 0
4 = load u64 2 0 0 8 0
5 = load u64 1 0 0 8 0
6 = add u64 4 5 0 0 0
ret 6
`);
  const leaf=link(framed,13).run;
  const fast=new DataView(memory.buffer);
  fast.setBigInt64(4096,7n,true);
  fast.setBigInt64(32,16384n,true);
  fast.setBigInt64(40,32768n,true);
  assert.throws(() => run(leaf,5n,4096n),WebAssembly.RuntimeError); // null cell
  cell=32n;
  assert.equal(run(leaf,5n,4096n),12n);
  assert.equal(fast.getBigInt64(16376,true),5n);
  cell=40n;
  assert.equal(run(leaf,11n,4096n),18n);
  assert.equal(fast.getBigInt64(32760,true),11n);
  assert.equal(fast.getBigInt64(16376,true),5n);
  assert.throws(() => run(leaf,13n,65535n),WebAssembly.RuntimeError);
  assert.equal(fast.getBigInt64(32,true),16384n);
  assert.equal(fast.getBigInt64(40,true),32768n);

  const cas=link(compile(`air 3
fn f u64 u64 u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = arg u64 0 0 0 0 2
3 = atomic_cas u64 0 1 2 8 0
ret 3
`),14).run;
  assert.equal(run(cas,4096n,0n,8n),7n);
  assert.equal(fast.getBigInt64(4096,true),7n);
  assert.equal(run(cas,4096n,7n,8n),7n);
  assert.equal(fast.getBigInt64(4096,true),8n);

  if (emitPoll) {
    const dst=join(dir,'poll.wasm');
    execFileSync(emitPoll,[dst]);
    const pollModule=new WebAssembly.Module(readFileSync(dst));
    cell=32n;
    fast.setBigInt64(32,16384n,true);
    fast.setBigInt64(24,8192n,true);
    let polls=0, fail=false, needsYield=false;
    const failure=new WebAssembly.Exception(new WebAssembly.Tag({parameters:[]}),[]);
    const poll=new WebAssembly.Instance(pollModule,{env:{
      memory,__aiwn_frame_cell:()=>cell,__indirect_function_table:table,
      __aiwn_scratch:scratch,__aiwn_table_index:new WebAssembly.Global({value:'i32'},30),
      __aiwn_ffi_suspend:(index,argc)=>{
        assert.equal(index,70n);
        assert.equal(argc,0n);
        assert.equal(fast.getBigInt64(32,true),16368n);
        polls++;
        if (fail) throw failure;
        fast.setUint8(48,0);
        return needsYield?1n:0n;
      },
    }}).exports.run;
    assert.equal(run(poll,3n),0n);
    assert.equal(polls,0);
    fast.setUint8(48,1);
    needsYield=true; /* Calls the existing table entry 6 with zero args. */
    assert.equal(run(poll,4n),0n);
    assert.equal(polls,1);
    assert.equal(fast.getBigInt64(32,true),16384n);
    fast.setUint8(48,1);
    fail=true;
    assert.throws(()=>run(poll,2n),e=>e===failure);
    assert.equal(fast.getBigInt64(32,true),16384n);
    fast.setUint8(48,0);
    const callDst=join(dir,'call.wasm');
    execFileSync(emitPoll,[callDst,'call']);
    let misses=0;
    const call=new WebAssembly.Instance(new WebAssembly.Module(readFileSync(callDst)),{env:{
      memory,__aiwn_frame_cell:()=>cell,__indirect_function_table:table,
      __aiwn_scratch:scratch,__aiwn_table_index:new WebAssembly.Global({value:'i32'},31),
      __aiwn_ffi:(index,argc,value)=>{
        assert.equal(index,6n);
        assert.equal(argc,1n);
        return value+100n;
      },
      __aiwn_ffi_suspend:(index,argc,value)=>{
        assert.equal(index,7n);
        assert.equal(argc,1n);
        return value+200n;
      },
      __aiwn_jit_call:(index,argc,value)=>{
        assert.equal(index,29n);
        assert.equal(argc,1n);
        assert.equal(fast.getBigInt64(32,true),16368n);
        misses++;
        return value*2n;
      },
    }}).exports.run;
    assert.equal(run(call,6n,10n),120n);
    assert.equal(run(call,7n,10n),220n);
    assert.equal(run(call,30n,4n),4n);
    assert.equal(misses,0);
    assert.equal(run(call,29n,10n),30n);
    assert.equal(misses,1);
    assert.equal(fast.getBigInt64(32,true),16384n);
    fast.setBigInt64(32,8192n,true);
    assert.throws(()=>run(call,6n,10n),WebAssembly.RuntimeError);
    assert.equal(fast.getBigInt64(32,true),8192n);
    fast.setBigInt64(32,16384n,true);
    const tryDst=join(dir,'try.wasm');
    execFileSync(emitPoll,[tryDst,'try']);
    const tryMod=new WebAssembly.Module(readFileSync(tryDst));
    const exceptionTag=new WebAssembly.Tag({parameters:['i64','i64']});
    const trial=new WebAssembly.Instance(tryMod,{env:{
      memory,__aiwn_frame_cell:()=>cell,__indirect_function_table:table,
      __aiwn_scratch:scratch,__aiwn_table_index:new WebAssembly.Global({value:'i32'},32),
      __aiwn_exn_tag:exceptionTag,
    }}).exports.run;
    assert.equal(run(trial,112n),17n);
    assert.equal(new DataView(memory.buffer).getBigInt64(128,true),1n);
    assert.equal(fast.getBigInt64(32,true),16384n);

    /* Non-escaping private scalar frame slot in a pure leaf omits __aiwn_frame_cell. */
    const leafFrameDst=join(dir,'frame_leaf.wasm');
    execFileSync(emitPoll,[leafFrameDst,'frame_leaf']);
    const leafFrameMod=new WebAssembly.Module(readFileSync(leafFrameDst));
    assert.equal(WebAssembly.Module.imports(leafFrameMod).some(i=>i.name==='__aiwn_frame_cell'),false);
    const leafFrameFn=new WebAssembly.Instance(leafFrameMod,{env:{
      memory,__indirect_function_table:table,__aiwn_scratch:scratch,
      __aiwn_table_index:new WebAssembly.Global({value:'i32'},33),
    }}).exports.run;
    assert.equal(run(leafFrameFn,19n,23n),42n);

    /* Escaping AIR_FRAME_ADDR (passed to ADD) must NOT be promoted and must use linear memory. */
    const escDst=join(dir,'frame_escape.wasm');
    execFileSync(emitPoll,[escDst,'frame_escape']);
    const escMod=new WebAssembly.Module(readFileSync(escDst));
    assert.equal(WebAssembly.Module.imports(escMod).some(i=>i.name==='__aiwn_frame_cell'),true);
    cell=32n;
    fast.setBigInt64(32,16384n,true);
    fast.setBigInt64(16376,0n,true);
    const escFn=new WebAssembly.Instance(escMod,{env:{
      memory,__aiwn_frame_cell:()=>cell,__indirect_function_table:table,
      __aiwn_scratch:scratch,__aiwn_table_index:new WebAssembly.Global({value:'i32'},34),
    }}).exports.run;
    assert.equal(run(escFn,77n),77n);
    assert.equal(fast.getBigInt64(16376,true),77n);
    assert.equal(fast.getBigInt64(32,true),16384n);
  }
} finally {
  rmSync(dir,{recursive:true,force:true});
}
console.log('AIR_WASM64_AUX_PASS');
