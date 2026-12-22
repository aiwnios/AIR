// Standalone Wasm frame model: a framed AIR function compiles without the
// late-link bundle ABI and restores its in-module frame arena on return.
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const [airc] = process.argv.slice(2);
const scratch = mkdtempSync(join(tmpdir(), 'air-wasm-frame-'));
try {
  const src = join(scratch, 'framed.air');
  writeFileSync(src, `air 3.1
fn framed i64 i64 %n
frame 16 0 0
block 0
1 = frame_addr i64 0 0 0 0 -8
2 = store i64 1 0 0 8 0
3 = load i64 1 0 0 8 0
4 = imm i64 0 0 0 0 1
5 = add i64 3 4 0 0 0
ret 5
`);
  // The same framed body must work on memory64 and memory32 (the i32 stack
  // pointer is extended/wrapped at the boundary).
  for (const target of ['wasm64', 'wasm32']) {
    const out = join(scratch, `framed-${target}.wasm`);
    execFileSync(airc, ['emit', target, src, out]);
    const bytes = readFileSync(out);
    assert(WebAssembly.validate(bytes), `invalid framed module (${target})`);
    const { run } = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;
    for (let n = 0; n < 1000; n++) assert.equal(run(BigInt(n)), BigInt(n) + 1n);
    // The frame arena is restored on return; repeated calls must not run out.
    for (let r = 0; r < 100000; r++) run(7n);
    assert.equal(run(41n), 42n);
  }

  // A frame address without a reserved frame is still rejected explicitly.
  const bad = join(scratch, 'bad.air');
  writeFileSync(bad, `air 3
fn f u64
block 0
0 = frame_addr u64 0 0 0 0 0
ret 0
`);
  let failed = false;
  try {
    execFileSync(airc, ['emit', 'wasm64', bad, join(scratch, 'bad.wasm')],
                 { stdio: 'pipe' });
  } catch (e) {
    failed = true;
    assert.match(String(e.stderr), /wasm frames require/);
  }
  assert(failed, 'zero-size frame was accepted');
} finally {
  rmSync(scratch, { recursive: true, force: true });
}
console.log('AIR_WASM_FRAME_PASS');
