/* Compile and invoke a standard Wasm module with one- and two-argument
 * table entries. The table import must work without any HolyC runtime. */
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const [encoder, airc] = process.argv.slice(2);
const work = mkdtempSync(join(tmpdir(), 'air-wasm-standard-'));
const module = path => new WebAssembly.Module(readFileSync(path));

function leaf(name, source) {
  const input = join(work, name + '.air');
  const output = join(work, name + '.wasm');
  writeFileSync(input, source);
  execFileSync(airc, ['emit', 'wasm32', input, output]);
  return new WebAssembly.Instance(module(output)).exports.run;
}

try {
  const mainPath = join(work, 'caller.wasm');
  execFileSync(encoder, [mainPath]);
  assert(readFileSync(mainPath).length > 0,
         `encoder wrote no module: ${encoder} ${mainPath}`);
  // The caller uses memory64 but has a normal table32 import.
  // Older engines without memory64 coverage are optional on this build.
  const memory64 = Uint8Array.of(0,97,115,109,1,0,0,0,5,3,1,4,0);
  if (!WebAssembly.validate(memory64)) process.exitCode = 77;
  else {
    const main = module(mainPath);
    assert.deepEqual(WebAssembly.Module.imports(main),
      [{module: 'env', name: '__indirect_function_table', kind: 'table'}]);
    const table = new WebAssembly.Table({initial: 201, element: 'anyfunc'});
    table.set(100, leaf('one', `fn f u64 u64
block 0
0 = arg u64 0 0 0 0 0
ret 0
`));
    table.set(200, leaf('two', `fn f u64 u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 1 0
2 = add u64 0 1 0 0 0
ret 2
`));
    const { run } = new WebAssembly.Instance(main, {env: {__indirect_function_table: table}}).exports;
    for (const x of [0n, 1n, 3n, 20n, 100000n]) assert.equal(run(x), 5n * x);
    console.log('AIR_WASM_STANDARD_CALLS_PASS');
  }
} finally {
  rmSync(work, {recursive: true, force: true});
}
