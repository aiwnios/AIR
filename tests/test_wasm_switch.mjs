import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import assert from 'node:assert/strict';

const [airc, source] = process.argv.slice(2);
const work = mkdtempSync(join(tmpdir(), 'air-wasm-switch-'));
const expected = [9n, 7n, 8n, 5n, 6n, 4n, 1n, 3n];
function compile(target, path) {
  const out = join(work, target + '.wasm');
  rmSync(out, { force: true });
  execFileSync(airc, ['emit', target, path, out]);
  const module = new WebAssembly.Module(readFileSync(out));
  return new WebAssembly.Instance(module).exports.run;
}

function fixture(keys, mask, backwards = false) {
  const cases = keys.map(k => Array.isArray(k)
    ? `${k[0]}..${k[1]}: hit` : `${k}: hit`).join(', ');
  const setup = mask == null ? '' : `    and.s64 %key, %key, ${mask};\n`;
  const begin = 'air 3\nfn f i64 i64 %key\n';
  const hit = 'hit:\n    ret 12;\n';
  const miss = 'miss:\n    ret 1;\n';
  const dispatch = `${setup}    switch.s64 %key, miss, ${cases};\n`;
  return backwards ? begin + '    bra dispatch;\n' + hit + 'dispatch:\n' + dispatch + miss
                   : begin + dispatch + hit + miss;
}

try {
  const probe = Uint8Array.of(0,0x61,0x73,0x6d,1,0,0,0,5,3,1,4,1);
  const targets = WebAssembly.validate(probe) ? ['wasm32', 'wasm64'] : ['wasm32'];
  for (const target of targets) {
    const run = compile(target, source);
    for (let i = -10n; i < 10n; i++)
      assert.equal(run((1n << 54n) + i), expected[Number(i & 7n)]);
    for (const backwards of [false, true]) {
      const file = join(work, 'ranges.air');
      writeFileSync(file, fixture([[-(1n << 61n), -1n], [5n, 10n],
                                  [1n << 60n, 1n << 61n]], null, backwards));
      const range = compile(target, file);
      assert.equal(range(-(1n << 61n)), 12n);
      assert.equal(range(-(1n << 61n) - 1n), 1n);
      assert.equal(range(-1n), 12n);
      assert.equal(range(0n), 1n);
      assert.equal(range(4n), 1n);
      assert.equal(range(5n), 12n);
      assert.equal(range(10n), 12n);
      assert.equal(range(11n), 1n);
      assert.equal(range(1n << 61n), 12n);
      assert.equal(range((1n << 61n) + 1n), 1n);
    }
    const samples = [
      [[-4n,-3n,-2n,-1n,0n,1n,2n,3n], null, false],
      [[-8n,-4n,1n,7n,55n], null, false],
      [[0n,1n,3n,8n,13n,15n], 15n, false],
      [[-8n,-4n,1n,7n,55n], null, true],
    ];
    for (const [keys, mask, backwards] of samples) {
      const file = join(work, 'compact.air');
      writeFileSync(file, fixture(keys, mask, backwards));
      const dispatch = compile(target, file);
      for (let x = -128n; x <= 128n; x++)
        assert.equal(dispatch(x), keys.includes(mask == null ? x : x & mask) ? 12n : 1n);
      assert.equal(dispatch(1n << 32n), mask == null ? 1n : 12n);
    }
    // Structured loop containing switch (GrHLine/GrVLine pattern) must not
    // fall back or miscompute branch_depth() across dense br_table/tree/compact.
    const loopSwitchFile = join(work, 'loop_switch.air');
    writeFileSync(loopSwitchFile, `air 3
fn f i64 i64 %n i64 %mode
  .reg .s64 %acc, %i, %k;
  .reg .pred %p;
  mov.s64 %acc, 0;
  mov.s64 %i, 0;
loop:
  setp.le.s64 %p, %n, %i;
  @%p bra done;
  and.s64 %k, %i, 3;
  switch.s64 %k, c_dft, 0: c0, 1: c1, 2: c2;
c0:
  add.s64 %acc, %acc, 1;
  bra step;
c1:
  add.s64 %acc, %acc, 10;
  bra step;
c2:
  add.s64 %acc, %acc, 100;
  bra step;
c_dft:
  add.s64 %acc, %acc, %mode;
step:
  add.s64 %i, %i, 1;
  bra loop;
done:
  ret %acc;
`);
    const runLoopSw = compile(target, loopSwitchFile);
    assert.equal(runLoopSw(8n, 1000n), 2222n);
  }
} finally {
  rmSync(work, { recursive: true, force: true });
}
