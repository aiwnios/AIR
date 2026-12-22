// Runs the aircc-emitted Wasm64 module and prints the same lines as the
// native reference. Exports use the Aiwnios 16-word ABI (16 x i64 -> i64).
import { readFileSync } from 'node:fs';

const [modulePath, expectedPath, target = 'wasm64'] = process.argv.slice(2);
const bareMemory64 = Uint8Array.of(0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 5, 3, 1, 4, 1);
if (target === 'wasm64' && !WebAssembly.validate(bareMemory64)) {
  console.log('SKIP: this Node does not support memory64');
  process.exit(77);
}
const bytes = readFileSync(modulePath);
if (!WebAssembly.validate(bytes)) {
  console.error('invalid emitted module');
  process.exit(1);
}
const instance = new WebAssembly.Instance(new WebAssembly.Module(bytes), {});
const e = instance.exports;
const z = Array(15).fill(0n);
const lines = [];
lines.push([e.add3(1n, 2n, 3n, ...z), e.twice(4n, ...z), e.quad(4n, ...z),
            e.sum_to(100n, ...z), e.addi(3n, 4n, ...z), e.mix(5n, 9n, ...z),
            e.choose(9n, 4n, ...z), e.choose(4n, 9n, ...z)].map(String).join(' '));
// ILP32 longs are 4 bytes, so the buffer element type follows the target.
const wide = target === 'wasm64';
const mem = wide ? new BigInt64Array(e.memory.buffer) : new Int32Array(e.memory.buffer);
const base = wide ? 4096 : 8192; // 32 KiB, above static data, below the frames
for (let i = 0; i < 4; i++) mem[base + i] = wide ? BigInt(i + 1) : i + 1;
lines.push(String(e.crunch(32768n, 4n, ...z)));
lines.push([mem[base], mem[base + 1], mem[base + 2], mem[base + 3]].map(String).join(' '));
lines.push(String(e.peek(32768n, ...z)));
const z16 = Array(16).fill(0n);
const a = e.bump(...z16), c = e.bump(...z16), t = e.sum_table(...z16);
const msg = e.msg0(...z16), fc = e.first_char(...z16), g = e.bump(...z16);
lines.push([a, c, t, msg, fc, g].map(String).join(' '));
lines.push([e.pick(0n, 3n, 4n, ...z), e.pick(1n, 3n, 4n, ...z),
            e.call_global(5n, 6n, ...z)].map(String).join(' '));
lines.push([e.loop_mix(12n, ...z), e.nested(5n, ...z), e.wloop(9n, ...z),
            e.dowhile(7n, ...z)].map(String).join(' '));
lines.push([e.swloop(11n, ...z), e.early(50n, ...z)].map(String).join(' '));
const got = lines.join('\n') + '\n';
const want = readFileSync(expectedPath, 'utf8');
if (got !== want) {
  console.error('wasm/native mismatch:\n--- wasm ---\n' + got + '--- native ---\n' + want);
  process.exit(1);
}
console.log('WASM_NATIVE_MATCH');
