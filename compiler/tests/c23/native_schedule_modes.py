"""Public driver: FULL schedules without e-graph rewriting on every shared backend."""
import re
import subprocess as sp
import sys
import tempfile
from pathlib import Path

cc = Path(sys.argv[1]).absolute()
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    source = root / "modes.c"
    # The e-graph combines constant coefficients in this unsigned expression.
    # FULL must not silently enable extraction, nor should it disable scheduling.
    source.write_text("unsigned long factor(unsigned long x){return x*5-x*3;}\n"
                      "unsigned long chain(unsigned long a,unsigned long b,unsigned long c,"
                      "unsigned long d,unsigned long e,unsigned long f)"
                      "{return (a*b+c*d)^(b-d+e*f)^(a+e*d);}\n"
                      "unsigned long join2(unsigned long a,unsigned long b){unsigned long v;"
                      "if(a&1)v=3+a;else v=7-b;return v^b;}\n")
    for arch in ("x86_64", "aarch64", "riscv64", "s390x"):
        flags = [] if arch == "x86_64" else ["--target=" + arch + "-linux-gnu"]
        def emitted(opt, *modes):
            proc = sp.run([cc, "-ffreestanding", "-std=c23", opt, *flags,
                           *("--air-schedule=" + m for m in modes), "-S", source,
                           "-o", "-"], text=True, capture_output=True, timeout=30, check=True)
            data = [tok for line in proc.stdout.splitlines() if line.strip().startswith(".byte ")
                    for tok in re.findall(r"0x([a-fA-F0-9]{2})", line)]
            assert data, (arch, opt, modes)
            return bytes.fromhex("".join(data))
        full, fast, eg = [emitted("-O2", m) for m in ("full", "fast", "egraph")]
        assert full != fast, (arch, "FULL accidentally took the FAST path")
        assert full != eg, (arch, "FULL accidentally ran the e-graph")
        assert emitted("-O2") == eg, (arch, "changed default at O2")
        assert emitted("-O1") == emitted("-O1", "fast"), (arch, "changed default at O1")
        assert emitted("-O2", "egraph", "full") == full, (arch, "last option ignored")
        assert emitted("-O2", "full", "fast") == fast, (arch, "last option ignored")
print("AIRCC_NATIVE_SCHEDULER_MODES_PASS")
