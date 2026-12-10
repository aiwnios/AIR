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
    ? `switchrange ${k[0]} ${k[1]} ${backwards ? 1 : 2}`
    : `switchcase ${k} ${backwards ? 1 : 2}`).join('\n');
  const first = `air 3\nfn f i64 i64\n${cases}\nswitchmap 0 ${keys.length} 3\n`;
  if (backwards) return first + `slot i64
block 0
0 = arg i64 0 0 0 0 0
1 = vset i64 0 0 0 0 0
jmp 2
block 1
2 = imm i64 0 0 0 0 12
ret 2
block 2
3 = vget i64 0 0 0 0 0
switch 3 0
block 3
4 = imm i64 0 0 0 0 1
ret 4
`;
  const sel = mask == null ? 'switch 0 0' :
    `1 = imm i64 0 0 0 0 ${mask}\n2 = and i64 0 1 0 0 0\nswitch 2 0`;
  const v = mask == null ? 1 : 3;
  return first + `block 0
0 = arg i64 0 0 0 0 0
${sel}
block 1
trap
block 2
${v} = imm i64 0 0 0 0 12
ret ${v}
block 3
${v + 1} = imm i64 0 0 0 0 1
ret ${v + 1}
`;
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
  }
} finally {
  rmSync(work, { recursive: true, force: true });
}
