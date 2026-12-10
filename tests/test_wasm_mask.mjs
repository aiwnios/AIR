import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import assert from 'node:assert/strict';

const [airc] = process.argv.slice(2);
const work = mkdtempSync(join(tmpdir(), 'air-wasm-mask-'));
const probe = Uint8Array.of(0,0x61,0x73,0x6d,1,0,0,0,5,3,1,4,1);
const targets = WebAssembly.validate(probe) ? ['wasm32', 'wasm64'] : ['wasm32'];
try {
  for (const target of targets) for (const eq of [true,false])
    for (const dispatcher of [false,true]) for (const mask of [
      0xc0n, 1n << 63n, 0x810000000000001fn, null,
    ]) {
      const prefix = 'air 3\nfn f u64 u64 u64\n';
      const condition = start => `${start} = arg u64 0 0 0 0 0
${start+1} = ${mask === null ? 'arg u64 0 0 0 0 1' : `imm u64 0 0 0 0 ${mask}`}
${start+2} = and u64 ${start} ${start+1} 0 0 0
${start+3} = imm u64 0 0 0 0 0
${start+4} = icmp bool ${start+2} ${start+3} 0 ${eq ? 0 : 1} 0
jnz ${start+4} ${dispatcher ? 1 : 2}
`;
      const source = dispatcher ?
        prefix + 'block 0\njmp 2\nblock 1\n0 = imm u64 0 0 0 0 42\nret 0\nblock 2\n' +
          condition(1) + 'block 3\n6 = imm u64 0 0 0 0 19\nret 6\n' :
        prefix + 'block 0\n' + condition(0) +
          'block 1\n5 = imm u64 0 0 0 0 19\nret 5\nblock 2\n6 = imm u64 0 0 0 0 42\nret 6\n';
      const file = join(work, 'input.air');
      const out = join(work, 'result.wasm');
      writeFileSync(file, source);
      rmSync(out, { force:true });
      execFileSync(airc, ['emit', target, file, out]);
      const run = new WebAssembly.Instance(new WebAssembly.Module(readFileSync(out))).exports.run;
      for (let k=0n; k<64n; k++) {
        const x = 1n << k, y = 0xa30269418a652bc0n;
        const zero = (x & (mask ?? y)) === 0n;
        assert.equal(run(x,y), zero === eq ? 42n : 19n);
      }
    }
} finally {
  rmSync(work, { recursive:true, force:true });
}
