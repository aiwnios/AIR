// Runs the aircc-emitted Wasm64 module as a WASI command under node:wasi and
// checks the exit code produced by _start -> main -> proc_exit.
import { readFileSync } from 'node:fs';
import { WASI } from 'node:wasi';

const [modulePath, expected] = process.argv.slice(2);
const bytes = readFileSync(modulePath);
if (!WebAssembly.validate(bytes)) {
  console.error('invalid emitted module');
  process.exit(1);
}
const wasi = new WASI({ version: 'preview1', args: [], env: {} });
const instance = new WebAssembly.Instance(new WebAssembly.Module(bytes),
                                         wasi.getImportObject());
if (typeof instance.exports._start !== 'function') {
  console.error('module does not export _start');
  process.exit(1);
}
const code = wasi.start(instance);
if (code !== Number(expected)) {
  console.error(`WASI exit mismatch: got ${code}, want ${expected}`);
  process.exit(1);
}
console.log('WASI_EXIT_OK', code);
