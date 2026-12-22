import assert from 'node:assert/strict';
import { execFileSync, spawnSync } from 'node:child_process';
import { existsSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const [airc, loop, target='wasm64'] = process.argv.slice(2);
const wide = target === 'wasm64';
const bareMemory64 = Uint8Array.of(0,0x61,0x73,0x6d,1,0,0,0,5,3,1,4,1);
if (wide && !WebAssembly.validate(bareMemory64)) {
  console.log('SKIP: this Node does not support memory64');
  process.exit(77);
}
const scratch = mkdtempSync(join(tmpdir(), 'air-wasm64-'));
let count = 0;
function emit(source, onDisk = false) {
  const file = join(scratch, String(count++));
  const input = onDisk ? source : file + '.air';
  if (!onDisk) writeFileSync(input, source);
  execFileSync(airc, ['emit', target, input, file]);
  const bytes = readFileSync(file);
  assert(WebAssembly.validate(bytes), 'invalid emitted module');
  return new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;
}
try {
  const { run } = emit(loop, true);
  for (let n = -3; n < 128; n++)
    assert.equal(run(BigInt(n)), BigInt(n > 0 ? n * (n + 1) / 2 : 0));
  // Skipping the loop from its preheader, multiple latches, exits from
  // inside the loop, and an external entry into its body (dispatcher
  // fallback). All terminate, so compare against the same JS oracle.
  for (const alternateEntry of [false,true]) {
    const run=emit(`air 3
fn f i64 i64 %n i64 %mode
  .reg .s64 %sum, %odd;
  .reg .pred %p;
  mov.s64 %sum, 0;
  setp.lt.s64 %p, %n, 0;
  @%p bra skip;
  ${alternateEntry ? 'setp.eq.s64 %p, %mode, 2;\n  @%p bra odd;' : ''}
head:
  setp.le.s64 %p, %n, 0;
  @%p bra done;
  setp.eq.s64 %p, %sum, 19;
  @%p bra skip;
  and.s64 %odd, %n, 1;
  setp.ne.s64 %p, %odd, 0;
  @%p bra odd;
  add.s64 %sum, %sum, 1;
  sub.s64 %n, %n, 1;
  bra head;
odd:
  add.s64 %sum, %sum, 3;
  sub.s64 %n, %n, 1;
  bra head;
skip:
  sub.s64 %sum, %sum, 99;
done:
  ret %sum;
`).run;
    for (let n=-4;n<72;n++) for (const mode of [1,2]) {
      let x=n,sum=0;
      if (x<0) sum-=99;
      else {
        if (alternateEntry && mode===2) {sum+=3; x--;}
        while(x>0) {
          if (sum===19) {sum-=99; break;}
          sum+=(x&1)?3:1; x--;
        }
      }
      assert.equal(run(BigInt(n),BigInt(mode)),BigInt(sum));
    }
  }
  // With the latch at the very end the loop has no fallthrough; the Wasm
  // validator still needs a bottom-typed function tail. A self-edge uses
  // the loop label directly, even when the previous block is a return.
  const finalLoop=emit(`air 3
fn f i64 i64 %n
  .reg .pred %p;
loop:
  setp.le.s64 %p, %n, 0;
  @!%p bra again;
  ret %n;
again:
  sub.s64 %n, %n, 2;
  bra loop;
`).run;
  for (let x=0n;x<90n;x++) assert.equal(finalLoop(x),-(x%2n));
  // Forward branches cross multiple nested labels and rejoin once.
  const forward = emit(`air 3
fn forward u64 u64 %x u64 %y
  .reg .u64 %r;
  .reg .pred %p;
  setp.eq.u64 %p, %x, 0;
  @%p bra zero;
  setp.eq.u64 %p, %y, 0;
  @%p bra no_y;
  mov.u64 %r, 33;
  bra finish;
no_y:
  mov.u64 %r, 22;
  bra finish;
zero:
  mov.u64 %r, 11;
finish:
  ret %r;
`).run;
  for (const x of [0n, 1n, 0x100000000n, -1n])
    for (const y of [0n, 1n, 0x100000000n])
      assert.equal(forward(x, y), x === 0n ? 11n : y === 0n ? 22n : 33n);
  const narrow = emit(`air 3
fn f i8 i8 %x i8 %y
  .reg .s8 %sum;
  add.s8 %sum, %x, %y;
  ret %sum;
`).run;
  for (let x = -128; x <= 127; x++) for (let y = -128; y <= 127; y++)
    assert.equal(narrow(BigInt(x), BigInt(y)), BigInt.asIntN(8, BigInt(x + y)));

  // All scalar widths, every operation family, with signed boundaries and
  // high-bit inputs. The Wasm ABI returns signed JS BigInts for i64 results.
  for (const width of [8, 16, 32, 64]) for (const signed of [false, true]) {
    const t = (signed ? 'i' : 'u') + width;
    for (const op of ['mul', signed?'sdiv':'udiv', signed?'smod':'umod']) {
      const run = emit(`air 3
fn f ${t} ${t}
block 0
0 = arg ${t} 0 0 0 0 0
1 = imm ${t} 0 0 0 0 8
2 = ${op} ${t} 0 1 0 0 0
ret 2
`).run;
      const limit=1n<<BigInt(width-1);
      const canon = signed ? BigInt.asIntN : BigInt.asUintN;
      for (const x of [0n, 1n, -1n, -7n, -8n, -9n, limit, limit-1n,
                       -limit+1n, (1n<<(BigInt(width)+2n))+15n]) {
        const a=canon(width,x);
        const r=op==='mul'?a*8n:op.endsWith('div')?a/8n:a%8n;
        assert.equal(run(BigInt.asIntN(64,x)),BigInt.asIntN(64,canon(width,r)));
      }
    }
  }
  for (const width of [8, 16, 32, 64]) for (const signed of [false, true]) {
    const t=(signed?'i':'u')+width;
    const canon=signed?BigInt.asIntN:BigInt.asUintN;
    const sign=1n<<BigInt(width-1);
    for (const d of [7n, 10n, sign-1n, signed?-7n:sign+1n]) {
      for (const mode of ['div','rem','eq','ne']) {
        const divided=mode==='div';
        const cmp=mode==='eq'||mode==='ne';
        const run=emit(`air 3
fn f ${cmp?'i64':t} ${t}
block 0
0 = arg ${t} 0 0 0 0 0
1 = imm ${t} 0 0 0 0 ${BigInt.asUintN(width,d)}
2 = ${signed?'s':'u'}${divided?'div':'mod'} ${t} 0 1 0 0 0
${cmp?`3 = imm ${t} 0 0 0 0 0
4 = icmp bool 2 3 0 ${mode==='eq'?0:1} 0
ret 4`:'ret 2'}
`).run;
        for (const input of [0n, 1n, d, d-1n, d+1n, -1n, -d, -d-1n,
                             sign, sign-1n, sign+1n, 2n*sign-1n]) {
          const x=canon(width,input);
          const r=divided?x/d:x%d;
          const expected=cmp?BigInt((r===0n)===(mode==='eq')):canon(width,r);
          assert.equal(run(BigInt.asIntN(64,input)),BigInt.asIntN(64,expected));
        }
      }
    }
  }
  for (const [d, x] of [[0n, 42n], [(1n<<64n)-1n, -(1n<<63n)]]) {
    const run=emit(`air 3
fn f i64 i64
block 0
0 = arg i64 0 0 0 0 0
1 = imm i64 0 0 0 0 ${d}
2 = sdiv i64 0 1 0 0 0
ret 2
`).run;
    assert.throws(() => run(x), WebAssembly.RuntimeError);
  }
  for (const t of ['f32','f64']) {
    const run=emit(`air 3
fn f ${t} ${t}
block 0
0 = arg ${t} 0 0 0 0 0
1 = fneg ${t} 0 0 0 0 0
2 = fneg ${t} 1 0 0 0 0
ret 2
`).run;
    for(const x of [0,-0,1.25,-2.5,Infinity,-Infinity,NaN]) assert(Object.is(run(x),x));
  }
  const mem = emit(`air 3
fn f f32 u64 %src u64 %dst
    .reg .f32 %value;
    ld.f32 %value, %src;
    ir.fneg.f32 %value, %value, 0, 0, 0, 0;
    st.f32 %dst, %value;
    ret %value;
`);
  assert.equal(mem.memory.grow(wide?0n:0), wide?1n:1);
  const bytes = new DataView(mem.memory.buffer);
  bytes.setFloat32(9, 3.25, true);
  bytes.setUint8(24, 203);
  assert.equal(mem.run(9n, 20n), -3.25);
  assert.equal(bytes.getFloat32(20, true), -3.25);
  assert.equal(bytes.getUint8(24), 203);
  // memory64 keeps the full address and traps; wasm32 truncates to 32 bits.
  if (wide) assert.throws(() => mem.run(0x100000009n, 20n), WebAssembly.RuntimeError);
  else assert.equal(mem.run(0x100000009n, 20n), -3.25);
  const bulk = emit(`air 3
fn f u64 u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = memset_small u64 0 0 0 166 32
3 = memcpy_small u64 1 0 0 0 31
ret 1
`);
  assert.equal(bulk.run(5n,13n),13n);
  const bytesBulk = new Uint8Array(bulk.memory.buffer);
  assert.deepEqual([...bytesBulk.slice(4,45)], [0,...Array(39).fill(166),0]);
  if (wide) assert.throws(() => bulk.run(5n,0x10000000dn), WebAssembly.RuntimeError);
  else assert.equal(bulk.run(5n,0x10000000dn), 0x10000000dn);
  for (let op = 0; op < 3; op++) {
    const vec = emit(`air 3
fn f u64 u64 u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = arg u64 0 0 0 0 2
3 = v128_bin_mem u64 0 1 2 ${op} 0
ret 3
`);
    const mem = new Uint8Array(vec.memory.buffer, 0, 64);
    for (let dst = 0; dst < 45; dst++) for (let src = 0; src < 45; src++) {
      for (let i = 0; i < 64; i++) mem[i] = i * 97 + dst * 17 + src;
      const expected = [...mem];
      for (let i = 0; i < 16; i++) {
        const a = mem[src+i], b = mem[23+i];
        expected[dst+i] = op === 0 ? a&b : op === 1 ? a|b : a^b;
      }
      assert.equal(vec.run(BigInt(dst),BigInt(src),23n),BigInt(dst));
      assert.deepEqual([...mem],expected);
    }
    const before = [...mem];
    assert.throws(() => vec.run(1n,65522n,23n), WebAssembly.RuntimeError);
    assert.deepEqual([...mem],before);
  }
  const high = emit(`air 3
fn f u64 u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = umulhi u64 0 1 0 0 0
ret 2
`).run;
  const edge = [0n, 1n, 0xffffffffn, 0x100000000n, 0x8000000000000000n, 0xffffffffffffffffn];
  function checkMul(a,b) { assert.equal(BigInt.asUintN(64,high(a,b)),(a*b)>>32n>>32n); }
  for (const a of edge) for (const b of edge) checkMul(a,b);
  let seed = 0x5c324bbn;
  function next() { seed=BigInt.asUintN(64,seed*6364136223846793005n+1n); return seed; }
  for (let i=0;i<10000;i++) checkMul(next(),next());
  for (const feature of ["", "feature simd128"])
  for (const count of [1,2,3,4,7,8,15,16,17,31,32,33,63,64,65,127,128]) {
    const cmp = emit(`air 3
fn f u64 u64 u64
${feature}
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = memcmp_small u64 0 1 0 0 ${count}
ret 2
`);
    const m = new Uint8Array(cmp.memory.buffer);
    for (let i=0;i<count;i++) m[17+i]=m[257+i]=(i*97+53)&255;
    assert.equal(cmp.run(17n,257n),0n);
    for (let i=0;i<count;i++) {
      m[257+i]^=255;
      assert.equal(cmp.run(17n,257n),1n);
      m[257+i]^=255;
    }
    const end=65536-count;
    m.copyWithin(end,17,17+count);
    assert.equal(cmp.run(17n,BigInt(end)),0n); // last legal byte; never overread
    m[end]^=1; // mismatch in the first chunk must not bypass a later trap
    assert.throws(() => cmp.run(17n,65537n-BigInt(count)),WebAssembly.RuntimeError);
  }
  const rounding = emit(`air 3
fn f f64 f32 f32
block 0
0 = arg f32 0 0 0 0 0
1 = arg f32 0 0 0 0 1
2 = fadd f32 0 1 0 0 0
3 = fconvert f64 2 0 0 0 0
ret 3
`).run;
  assert.equal(rounding(16777216, 1), 16777216);
  assert(Object.is(rounding(-0, -0), -0));
  const saturate = emit(`air 3
fn f u64 f64
block 0
0 = arg f64 0 0 0 0 0
1 = f2u u64 0 0 0 0 0
ret 1
`).run;
  assert.equal(saturate(NaN), 0n);
  assert.equal(saturate(-1), 0n);
  assert.equal(saturate(Infinity), -1n);
  const signedDiv = emit(`air 3
fn f i64 i64 i64
block 0
0 = arg i64 0 0 0 0 0
1 = arg i64 0 0 0 0 1
2 = sdiv i64 0 1 0 0 0
ret 2
`).run;
  assert.equal(signedDiv(-27n, 8n), -3n);
  assert.throws(() => signedDiv(1n, 0n), WebAssembly.RuntimeError);
  for (const width of [1, 2, 4, 8]) {
    const bits = width * 8;
    const { run: cas, memory } = emit(`air 3
fn f u64 u64 %ptr u64 %expected u64 %replacement
    .reg .u${bits} %e, %r;
    .reg .u64 %old;
    cvt.u${bits}.u64 %e, %expected;
    cvt.u${bits}.u64 %r, %replacement;
    atom.cas.u${bits} %old, %ptr, %e, %r;
    ret %old;
`);
    assert(memory.buffer instanceof SharedArrayBuffer);
    const data = new DataView(memory.buffer);
    const initial = 0xffeeddccbbaa9988n;
    const mask = (1n << BigInt(8 * width)) - 1n;
    for (let off=0; off<8; off+=width) {
      data.setBigUint64(0, initial, true);
      const shift=BigInt(off*8), old=(initial>>shift)&mask;
      assert.equal(BigInt.asUintN(64,cas(BigInt(off),old^1n,1n)),old);
      assert.equal(data.getBigUint64(0,true),initial);
      assert.equal(BigInt.asUintN(64,cas(BigInt(off),old|~mask,-2n)),old);
      assert.equal(data.getBigUint64(0,true),
                   (initial&~(mask<<shift))|((-2n&mask)<<shift));
    }
    if (width>1) assert.throws(() => cas(1n,0n,1n), WebAssembly.RuntimeError);
  }
  for (const width of [1, 2, 4, 8]) {
    const initial = 0xffeeddccbbaa9988n;
    const mask = (1n << BigInt(8 * width)) - 1n;
    for (let op=0; op<5; op++) for (const signed of [false,true]) {
      const {run: rmw, memory} = emit(`air 3
fn f u64 u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = atomic_rmw u64 0 1 0 ${width+16*op+(signed?256:0)} 0
ret 2
`);
      assert(memory.buffer instanceof SharedArrayBuffer);
      const data = new DataView(memory.buffer), val=0xfedcbaan;
      for (let off=0; off<8; off+=width) {
        data.setBigUint64(0,initial,true);
        const shift=BigInt(off*8), old=(initial>>shift)&mask;
        const next=[old+val,old-val,old&val,old|val,old^val][op];
        const ret=rmw(BigInt(off),val);
        assert.equal(ret,signed?BigInt.asIntN(8*width,old):BigInt.asIntN(64,old));
        assert.equal(data.getBigUint64(0,true),
                     (initial&~(mask<<shift))|((next&mask)<<shift));
      }
      if (width>1) assert.throws(() => rmw(1n,1n), WebAssembly.RuntimeError);
    }
  }
  for (let mode=0; mode<8; mode++) {
    const {run: bit, memory}=emit(`air 3
fn f u64 u64 i64
block 0
0 = arg u64 0 0 0 0 0
1 = arg i64 0 0 0 0 1
2 = bitop u64 0 1 0 ${mode} 0
ret 2
`);
    const data=new Uint8Array(memory.buffer), kind=mode>>1;
    assert.equal(memory.buffer instanceof SharedArrayBuffer,!!(kind&&(mode&1)));
    for (const idx of [-13,-1,0,9,71]) for (const old of [0,1]) {
      const byte=16+(idx>>3), mask=1<<(idx&7);
      const original=(0xaa&~mask)|(old?mask:0);
      data.fill(0x5a,0,32); data[byte]=original;
      assert.equal(bit(16n,BigInt(idx)),BigInt(old));
      assert.equal(data[byte],[original,original|mask,original&~mask,original^mask][kind]);
      for(let j=0;j<32;j++) if(j!==byte) assert.equal(data[j],0x5a);
    }
  }
  /* Sunk memarg.offset operands and sunk ICMP->JNZ operands must stay live
   * across intervening same-type SSA values so local reuse never clobbers them. */
  const sunkMem = emit(`air 3
fn f u64 u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = add u64 0 1 0 0 0
3 = imm u64 0 0 0 0 8
4 = add u64 2 3 0 0 0
5 = imm u64 0 0 0 0 999
6 = xor u64 1 5 0 0 0
7 = load u64 4 0 0 8 0
8 = add u64 0 1 0 0 0
9 = imm u64 0 0 0 0 16
10 = add u64 8 9 0 0 0
11 = imm u64 0 0 0 0 777
12 = xor u64 0 11 0 0 0
13 = store u64 10 12 0 8 0
14 = add u64 7 6 0 0 0
15 = add u64 14 12 0 0 0
ret 15
`);
  const sunkMemDv = new DataView(sunkMem.memory.buffer);
  sunkMemDv.setBigUint64(160 + 8, 123456n, true);
  sunkMemDv.setBigUint64(160 + 16, 0n, true);
  assert.equal(sunkMem.run(128n, 32n), 123456n + (32n ^ 999n) + (128n ^ 777n));
  assert.equal(sunkMemDv.getBigUint64(160 + 16, true), 128n ^ 777n);

  const sunkCmp = emit(`air 3
fn f i64 i64 i64
slot i64
block 0
0 = arg i64 0 0 0 0 0
1 = arg i64 0 0 0 0 1
2 = add i64 0 1 0 0 0
3 = imm i64 0 0 0 0 10
4 = icmp i64 2 3 0 4 0
5 = imm i64 0 0 0 0 12345
6 = xor i64 0 5 0 0 0
7 = vset i64 6 0 0 0 0
jnz 4 2
block 1
8 = vget i64 0 0 0 0 0
9 = imm i64 0 0 0 0 100
10 = add i64 8 9 0 0 0
ret 10
block 2
11 = vget i64 0 0 0 0 0
12 = imm i64 0 0 0 0 200
13 = add i64 11 12 0 0 0
ret 13
`).run;
  assert.equal(sunkCmp(7n, 4n), (7n ^ 12345n) + 200n);
  assert.equal(sunkCmp(7n, 2n), (7n ^ 12345n) + 100n);
  // 128-bit integers are two i64 limbs in the shared frontend lowering. Run
  // the same op mix on Wasm: limb add with a carry, a cross-limb shift, and
  // the 64x64->128 high product. Compare against a BigInt oracle.
  {
    const run=emit(`air 3
fn f u64 u64 u64 u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = arg u64 0 0 0 0 2
3 = arg u64 0 0 0 0 3
4 = imm u64 0 0 0 0 1
5 = imm u64 0 0 0 0 63
6 = imm u64 0 0 0 0 0
7 = add u64 0 2 0 0 0
8 = icmp bool 7 0 0 6 0
9 = select u64 8 4 6 0 0
10 = add u64 1 3 0 0 0
11 = add u64 10 9 0 0 0
12 = shl u64 11 4 0 0 0
13 = shr u64 7 5 0 0 0
14 = or u64 12 13 0 0 0
15 = shl u64 7 4 0 0 0
16 = mul u64 0 2 0 0 0
17 = umulhi u64 0 2 0 0 0
18 = mul u64 1 2 0 0 0
19 = mul u64 0 3 0 0 0
20 = add u64 18 19 0 0 0
21 = add u64 17 20 0 0 0
22 = xor u64 15 14 0 0 0
23 = xor u64 22 21 0 0 0
ret 23
`).run;
    const M=(1n<<64n)-1n,M128=(1n<<128n)-1n;
    for (const [alo,ahi,blo,bhi] of [
        [0n,0n,0n,0n],[1n,0n,2n,0n],[M,M,M,M],
        [0x123456789abcdef0n,0x0fedcba987654321n,0xfedcba9876543210n,0x123456789abcdef0n],
        [1n<<63n,(1n<<64n)-1n,1n,1n],[7n,0n,M,42n]]) {
      const A=(ahi<<64n)|alo,B=(bhi<<64n)|blo;
      const sum=(A+B)&M128;
      const hi=(sum>>64n)&M,lo=sum&M;
      const shi=((hi<<1n)|(lo>>63n))&M,slo=(lo<<1n)&M;
      const mhi=((A*B)>>64n)&M;
      assert.equal(BigInt.asUintN(64,run(alo,ahi,blo,bhi)),(slo^shi^mhi)&M);
    }
  }
  const bad = join(scratch,'unsupported.air');
  writeFileSync(bad, `air 3
fn f u64
block 0
0 = frame_addr u64 0 0 0 0 0
ret 0
`);
  const dest = bad + '.wasm';
  const fail = spawnSync(airc, ['emit',target,bad,dest], {encoding:'utf8'});
  assert.equal(fail.status, 1);
  assert.match(fail.stderr,/unsupported\.air:4: wasm frames require/);
  assert(!existsSync(dest));
} finally {
  rmSync(scratch, { recursive:true, force:true });
}
console.log('AIR_' + target.toUpperCase() + '_PASS');
