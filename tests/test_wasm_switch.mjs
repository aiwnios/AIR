import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import assert from 'node:assert/strict';

const [airc, source] = process.argv.slice(2);
const work = mkdtempSync(join(tmpdir(), 'air-wasm-switch-'));
const expected = [9n, 7n, 8n, 5n, 6n, 4n, 1n, 3n];
try {
  const probe = Uint8Array.of(0,0x61,0x73,0x6d,1,0,0,0,5,3,1,4,1);
  const targets = WebAssembly.validate(probe) ? ['wasm32', 'wasm64'] : ['wasm32'];
  for (const target of targets) {
    const out = join(work, target + '.wasm');
    execFileSync(airc, ['emit', target, source, out]);
    const module = new WebAssembly.Module(readFileSync(out));
    const { run } = new WebAssembly.Instance(module).exports;
    for (let i = -10n; i < 10n; i++)
      assert.equal(run((1n << 54n) + i), expected[Number(i & 7n)]);
  }
} finally {
  rmSync(work, { recursive: true, force: true });
}
