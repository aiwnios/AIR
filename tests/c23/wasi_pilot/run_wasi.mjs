#!/usr/bin/env node
// Minimal WASI preview1 runner using only Node's built-in node:wasi module.
// Exposes zero custom host functions and zero compiler services: the Wasm
// module receives only standard wasi_snapshot_preview1 imports and explicit
// --dir=<guest>=<host> preopens.
import fs from "node:fs";
import { WASI } from "node:wasi";

const argv = process.argv.slice(2);
const preopens = {};
let wasmPath = null;
const guestArgs = [];

for (let i = 0; i < argv.length; i++) {
  const a = argv[i];
  if (wasmPath === null) {
    if (a.startsWith("--dir=")) {
      const spec = a.slice(6);
      const eq = spec.indexOf("=");
      if (eq < 0) {
        preopens[spec] = spec;
      } else {
        preopens[spec.slice(0, eq)] = spec.slice(eq + 1);
      }
      continue;
    }
    if (a === "--") {
      if (i + 1 >= argv.length) {
        console.error("usage: run_wasi.mjs [--dir=guest=host]... <module.wasm> [args...]");
        process.exit(2);
      }
      wasmPath = argv[++i];
      guestArgs.push(wasmPath, ...argv.slice(i + 1));
      break;
    }
    wasmPath = a;
    guestArgs.push(wasmPath, ...argv.slice(i + 1));
    break;
  }
}

if (!wasmPath) {
  console.error("usage: run_wasi.mjs [--dir=guest=host]... <module.wasm> [args...]");
  process.exit(2);
}

const bytes = fs.readFileSync(wasmPath);
const module = await WebAssembly.compile(bytes);
const imports = WebAssembly.Module.imports(module);
const nonWasi = imports.filter((imp) => imp.module !== "wasi_snapshot_preview1");
if (nonWasi.length > 0) {
  console.error(
    "refusing non-WASI imports:",
    nonWasi.map((imp) => `${imp.module}.${imp.name}`).join(", ")
  );
  process.exit(3);
}

const wasi = new WASI({
  version: "preview1",
  args: guestArgs,
  env: {},
  preopens,
});

const instance = await WebAssembly.instantiate(module, wasi.getImportObject());
const code = wasi.start(instance);
process.exit(typeof code === "number" ? code : 0);
