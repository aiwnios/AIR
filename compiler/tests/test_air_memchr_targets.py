"""AIR_MEMCHR and AIR_STRLEN lowerings on AArch64 and RV64, run under qemu.

Each AIR function is emitted to raw target words, embedded in a freestanding
harness and linked against a C checker. A nonzero process status is the
checker's failure code.
"""
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

airc = Path(sys.argv[1]).resolve()

SOURCES = {
    "m": """air 3
fn m u64 u64 u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = arg u64 0 0 0 0 2
3 = memchr u64 0 1 2 0 0
ret 3
""",
    "l": """air 3
fn l u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = strlen u64 0 0 0 0 0
ret 1
""",
}

HARNESS = """_Alignas(16) static unsigned char buf[192];
unsigned long m(unsigned long, unsigned long, unsigned long);
unsigned long l(unsigned long);
int test(void) {
  for (unsigned i = 0; i < 64; i++) buf[i] = (unsigned char)(i * 3 + 1);
  buf[10] = 0x77;
  if (m((unsigned long)buf, 0x77, 64) != (unsigned long)(buf + 10)) return 1;
  if (m((unsigned long)buf, 0x99, 64) != 0) return 2;
  if (m((unsigned long)buf, 0x77, 10) != 0) return 3;
  if (m((unsigned long)buf, 0x01, 0) != 0) return 4;
  char text[40];
  for (unsigned i = 0; i < 40; i++) text[i] = 'a';
  text[39] = 0;
  if (l((unsigned long)text) != 39) return 5;
  text[17] = 0;
  if (l((unsigned long)text) != 17) return 6;
  if (l((unsigned long)(text + 20)) != 19) return 7;

  /* Exercise every alignment, every first match/terminator position and
     short tails after several full words. All accesses stay in buf. */
  for (unsigned offset = 0; offset < 16; offset++) {
    unsigned char *p = buf + offset;
    for (unsigned n = 0; n < 96; n++) {
      for (unsigned i = 0; i < 160; i++) p[i] = (unsigned char)(0x77 ^ (1 + i % 2));
      p[n] = 0x77;
      p[n + 8] = 0x77;
      if (m((unsigned long)p, 0x177, n) != 0) return 8;
      if (m((unsigned long)p, 0x177, n + 1) != (unsigned long)(p + n)) return 9;
      if (m((unsigned long)p, 0x177, n + 16) != (unsigned long)(p + n)) return 10;

      for (unsigned i = 0; i < 160; i++) p[i] = (unsigned char)(i % 3 == 0 ? 1 : 255);
      p[n] = 0;
      p[n + 8] = 0;
      if (l((unsigned long)p) != n) return 11;
    }
  }
  return 0;
}
"""

TARGETS = {
    "aarch64": {
        "triple": "aarch64-linux-gnu",
        "runner": "qemu-aarch64",
        "entry": "bl test\nmov x8,#93\nsvc #0",
    },
    "rv64": {
        "triple": "riscv64-linux-gnu",
        "runner": "qemu-riscv64",
        "entry": "call test\nli a7,93\necall",
    },
}


def find(name):
    path = shutil.which(name)
    if path is None:
        print(f"AIR target test needs {name}", file=sys.stderr)
        sys.exit(77)
    return path


def run(cmd):
    p = sp.run(cmd, capture_output=True, text=True, timeout=60)
    if p.returncode:
        raise AssertionError((cmd, p.returncode, p.stdout, p.stderr))
    return p.stdout


def main():
    clang = find("clang")
    lld = find("ld.lld")
    with tempfile.TemporaryDirectory(prefix="air-mem-targets-") as tmp:
        work = Path(tmp)
        for target, spec in TARGETS.items():
            qemu = find(spec["runner"])
            lines = [".text", ".globl _start", "_start:", spec["entry"]]
            for name, source in SOURCES.items():
                air = work / f"{name}.air"
                air.write_text(source)
                raw = work / f"{name}-{target}.bin"
                run([airc, "check", air])
                run([airc, "emit", target, air, raw])
                machine = raw.read_bytes()
                if len(machine) % 4:
                    raise AssertionError(f"{target}/{name} emitted a nonword AIR function")
                words = [int.from_bytes(machine[i:i + 4], "little")
                         for i in range(0, len(machine), 4)]
                lines += [".p2align 2", f".globl {name}", f".type {name},@function", f"{name}:"]
                if target == "aarch64":
                    lines += [f".inst {w}" for w in words]
                else:
                    lines += [f".insn 4, 0x{w:08x}" for w in words]
                lines.append(f".size {name},.-{name}")
            asm = work / f"body-{target}.s"
            asm.write_text("\n".join(lines) + "\n")
            csrc = work / f"harness-{target}.c"
            csrc.write_text(HARNESS)
            elf = work / f"probe-{target}"
            run([clang, "-target", spec["triple"], "-ffreestanding",
                 "-fno-stack-protector", "-O2", "-nostdlib", "-static",
                 f"--ld-path={lld}", str(csrc), str(asm), "-o", str(elf)])
            p = sp.run([qemu, str(elf)], timeout=60)
            if p.returncode:
                raise AssertionError((target, "qemu status", p.returncode))
    print("memchr/strlen targets: AArch64 and RV64 emitted and executed under qemu")


if __name__ == "__main__":
    main()
