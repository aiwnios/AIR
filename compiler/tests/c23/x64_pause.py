#!/usr/bin/env python3
"""Check that PAUSE is a real instruction and a compiler memory barrier."""
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile


SOURCE = r"""
#if !__has_builtin(__builtin_ia32_pause)
#error missing builtin probe
#endif
int pause_between(int *p) {
    *p = 17;
    __builtin_ia32_pause();
    return *p;
}
int advance(int n) {
    while (n > 0) {
        __builtin_ia32_pause();
        --n;
    }
    return n;
}
int main(void) {
    int x = 0;
    return pause_between(&x) != 17 || x != 17 || advance(7);
}
"""


def main(air, gcc):
    with tempfile.TemporaryDirectory(prefix="air-c23-pause-") as temp:
        work = Path(temp)
        (work / "pause.c").write_text(SOURCE)
        # -S doesn't need GNU as for the final object at all. Make any
        # implicit GAS subprocess fail, including inline asm measurement.
        reject_as = {**os.environ, "AIRCC_AS": "/bin/false"}
        for opt in ("-O0", "-O2"):
            sp.run([air, opt, "-fno-integrated-as", "-S", "pause.c", "-o", "pause.s"],
                   cwd=work, env=reject_as, check=True)
            assembly = (work / "pause.s").read_text()
            assert "0xf3,0x90" in assembly, assembly
        rejected = sp.run([air, "-S", "-emit-llvm", "pause.c", "-o", "pause.ll"],
                          cwd=work, text=True, capture_output=True)
        assert rejected.returncode and not (work / "pause.ll").exists(), rejected.stderr
        for cc in (air, gcc):
            for opt in ("-O0", "-O2"):
                args = [cc, "-std=gnu11", opt, "-fno-builtin", "pause.c"]
                sp.run([*args, "-o", "pause"], cwd=work, check=True)
                sp.run([work / "pause"], cwd=work, check=True)
                sp.run([*args, "-c", "-o", "pause.o"], cwd=work, check=True)
                dis = sp.check_output(["objdump", "-dr", "pause.o"], cwd=work, text=True)
                body = dis.split("<pause_between>:", 1)[1].split("\n\n", 1)[0]
                first, last = re.split(r"\bpause\b", body)
                assert (re.search(r"\bmov[lq]?\s+\$0x11,\(%", first) or
                        re.search(r"\bmov[lq]?\s+\$0x11,(%\w+).*\bmov[lq]?\s+\1,\(%",
                                  first, re.S)), (cc, opt, body)
                assert re.search(r"\bmov\w*\s+\(%\w+\),%\w+", last), (cc, opt, body)
                assert not re.search(r"\b(?:[msl]fence|lock)\b", body), (cc, opt, body)
                loop = dis.split("<advance>:", 1)[1].split("\n\n", 1)[0]
                assert re.search(r"\bpause\b", loop), (cc, opt, loop)


if __name__ == "__main__":
    main(*sys.argv[1:])
