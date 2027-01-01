#!/usr/bin/env python3
"""Native C23 checked raw asm: authored effects, exact runtime and opaque vetoes."""
import os
import pathlib
import re
import subprocess as sp
import sys
import tempfile

aircc, gcc = sys.argv[1:]
source = pathlib.Path(__file__).with_name("witness.c")
wide = "avx2" in pathlib.Path("/proc/cpuinfo").read_text()
flags = ["-mavx2"] if wide else ["-DNO_WIDE"]
# expected (checked, memory, flags_written)
positive = {
    "add": (1, 0, 0xff), "early": (1, 0, 0xff), "load": (1, 3, 0),
    "carry": (1, 0, 0xff), "clobber": (1, 0, 0xff),
    "alias": (1, 3, 0x3f), "explicit_mem": (1, 1, 0),
    "explicit_cc": (1, 0, 0xff), "omitted_cc": (1, 0, 0x3f), "guard": (1, 0, 0), "guard_memory": (1, 3, 0xff),
}
negative = {"store", "opaque", "hidden_memory", "hidden_flags", "hidden_reg", "directive", "xfpr", "empty_write_only"}
if wide:
    positive["wide_contract"] = (1, 3, 0xff)
    negative.add("wide_opaque")
pat = re.compile(r"C23_ASM_CONTRACT (\w+) serial=\d+ checked=(\d+) gpr_only=(\d+) mem=(\d+) "
                 r"inputs=([0-9a-f]+) outputs=([0-9a-f]+) clobbers=([0-9a-f]+) pinned=([0-9a-f]+) flags=([0-9a-f]+)")
with tempfile.TemporaryDirectory() as tmp:
    d = pathlib.Path(tmp)
    for opt in ("-O0", "-O2", "-O3"):
        expected = None
        off_count = None
        for label, compiler, mode in (("gcc", gcc, None), ("default", aircc, "default"), ("off", aircc, "0"), ("on", aircc, "1")):
            out = d / label
            env = dict(os.environ)
            if mode is not None:
                env["AIR_C23_ASM_CONTRACT_TRACE"]="1"
                if mode=="default":
                    env.pop("AIR_C23_ASM_CONTRACT",None)
                else:
                    env["AIR_C23_ASM_CONTRACT"]=mode
            result = sp.run([compiler, opt, *flags, str(source), "-o", str(out)], env=env,
                            check=True, text=True, capture_output=True)
            data = sp.check_output([out])
            if expected is None:
                expected = data
            assert data == expected
            if mode is None:
                continue
            rows = {m[1]: (int(m[2]), int(m[3]), int(m[4]), int(m[9],16)) for m in pat.finditer(result.stderr)}
            assert set(rows) == set(positive) | negative, (opt,label,rows,result.stderr)
            if mode != "1":
                assert all(not c and not g for c,g,_,_ in rows.values()), rows
            else:
                for name,(c,mem,f) in positive.items():
                    assert rows[name] == (c,c,mem,f), (opt,name,rows[name])
                for name in negative:
                    assert rows[name][:2] == (0,0), (opt,name,rows[name])
            if wide:
                counts = []
                for name in ("wide_contract","wide_opaque"):
                    asm=sp.check_output(["objdump","-d",f"--disassemble={name}",out],text=True)
                    counts.append(asm.count("vzeroupper"))
                if mode != "1":
                    off_count = counts
                    assert counts[0] == counts[1] and counts[0] >= 2, (opt,counts)
                else:
                    assert counts == [off_count[0]-1,off_count[1]], (opt,counts,off_count)
        print(opt, expected.decode().strip())
