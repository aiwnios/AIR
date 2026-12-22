import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import assert from 'node:assert/strict';

const [airc, examples, target] = process.argv.slice(2);
const memory64 = Uint8Array.of(0,0x61,0x73,0x6d,1,0,0,0,5,3,1,4,1);
if (target === 'wasm64' && !WebAssembly.validate(memory64)) process.exit(77);

const dir = mkdtempSync(join(tmpdir(), 'air-practical-'));
const base = 100;
function compile(name) {
  const wasm = join(dir, name + '.wasm');
  execFileSync(airc, ['emit', target, join(examples, name + '.air'), wasm]);
  return new WebAssembly.Instance(new WebAssembly.Module(readFileSync(wasm))).exports;
}

try {
  const hash = compile('fnv1a64');
  const bytes = new Uint8Array(hash.memory.buffer);
  bytes.set(new TextEncoder().encode('hello'),base);
  const unsigned = x => BigInt.asUintN(64, x);
  assert.equal(unsigned(hash.run(0n,0n)),0xcbf29ce484222325n);
  assert.equal(unsigned(hash.run(BigInt(base),5n)),0xa430d84680aabd0bn);
  for (let n=0,h=0xcbf29ce484222325n;n<256;n++) {
    bytes[base+n]=n;
    h=unsigned((h^BigInt(n))*1099511628211n);
    assert.equal(unsigned(hash.run(BigInt(base),BigInt(n+1))),h);
  }

  const ascii = compile('ascii_upper');
  const text = new Uint8Array(ascii.memory.buffer);
  text[base-1]=0xa1;
  text[base+256]=0xa2;
  for (let n=0;n<256;n++) text[base+n]=n;
  assert.equal(ascii.run(0n,0n),0n);
  assert.equal(ascii.run(BigInt(base),256n),26n);
  for (let n=0;n<256;n++) assert.equal(text[base+n],n>=97&&n<=122?n-32:n);
  assert.equal(text[base-1],0xa1);
  assert.equal(text[base+256],0xa2);
  assert.equal(ascii.run(BigInt(base),256n),0n);

  const clip = compile('clip_f32');
  const view = new DataView(clip.memory.buffer);
  const samples = [99,-Infinity,-1,-0.5,-0,0,0.25,0.5,2,Infinity,NaN,88];
  const expect = [99,-0.5,-0.5,-0.5,-0,0,0.25,0.5,0.5,0.5,NaN,88];
  samples.forEach((v,i)=>view.setFloat32(base+4*i,v,true));
  view.setUint32(base+40,0x7fc12345,true);
  assert.equal(clip.run(0n,0n,-0.5,0.5),0n);
  assert.equal(clip.run(BigInt(base+4),10n,-0.5,0.5),4n);
  expect.forEach((v,i)=>assert(Object.is(view.getFloat32(base+4*i,true),v)));
  assert.equal(view.getUint32(base+40,true),0x7fc12345);
  assert.equal(clip.run(BigInt(base+4),10n,-0.5,0.5),0n);
  console.log(`AIR_PRACTICAL_PASS ${target}`);
} finally {
  rmSync(dir,{recursive:true,force:true});
}
