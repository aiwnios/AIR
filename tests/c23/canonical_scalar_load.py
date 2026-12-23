"""Normal scalar objects and narrower storage keep their value contract."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

aircc = str(Path(sys.argv[1]).resolve())
src = r"""
#include <stdint.h>
#include <stdatomic.h>
long read32(const int32_t *p) { return *p; }
long read16(const int16_t *p) { return *p; }
long read8(const int8_t *p) { return *p; }
unsigned long read_u32(const uint32_t *p) { return *p; }
unsigned long read_u16(const uint16_t *p) { return *p; }
unsigned long read_u8(const uint8_t *p) { return *p; }
long read5(const _BitInt(5) *p) { return *p; }
long read9(const _BitInt(9) *p) { return *p; }
long readbool(const _Bool *p) { return *p; }
long readv(const volatile int8_t *p) { return *p; }
long reada(const _Atomic int8_t *p) { return *p; }
unsigned lit32(void) { return 4294967289u; }
unsigned long long lit64(void) { return 4294967289ull; }
int lit_s8(void) { return (signed char)0x83u; }
unsigned lit_u8(void) { return (unsigned char)0x1234u; }
int main(void) {
    if (lit32() != lit64() || lit_s8() != -125 || lit_u8() != 0x34u) return 2;
    const int32_t s32[] = { INT32_MIN, -125, 0, INT32_MAX };
    const int16_t s16[] = { INT16_MIN, -125, 0, INT16_MAX };
    const int8_t s8[] = { INT8_MIN, -125, 0, INT8_MAX };
    const uint32_t u32[] = { UINT32_MAX, 125, 0, UINT32_MAX/2 };
    const uint16_t u16[] = { UINT16_MAX, 125, 0, UINT16_MAX/2 };
    const uint8_t u8[] = { UINT8_MAX, 125, 0, UINT8_MAX/2 };
    for (unsigned j=0;j<4;++j)
        if (read32(s32+j)!=s32[j]||read16(s16+j)!=s16[j]||read8(s8+j)!=s8[j]||
            read_u32(u32+j)!=u32[j]||read_u16(u16+j)!=u16[j]||read_u8(u8+j)!=u8[j])
            return 1;
    _BitInt(5) a=-9; _BitInt(9) b=-187;
    _Bool truthy=1; volatile int8_t v=-41; _Atomic int8_t t=-92;
    return !(read5(&a)==-9&&read9(&b)==-187&&readbool(&truthy)==1&&readv(&v)==-41&&reada(&t)==-92);
}
"""
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    inp = root / "loads.c"
    inp.write_text(src)
    for opt in ("-O0", "-O2"):
        output = root / "loads"
        sp.run([aircc, "-std=c23", opt, inp, "-o", output], check=True, timeout=30)
        sp.run([output], check=True, timeout=30)
    text = sp.check_output(
        [aircc, "-std=c23", "-O2", "-fverbose-asm", "-S", inp, "-o", "-"],
        text=True, timeout=30,
    )
    counts = dict(re.findall(r"# AIR lowered (\w+): values=(\d+)", text))
    # The current shared-CIR pipeline retains one extra value.
    # Narrow word literals should be as direct as known 64-bit literals.
    assert counts.get("lit32") == counts.get("lit64") == "1", counts
    assert counts.get("read32") == "3", counts
print("AIRCC_CANONICAL_SCALAR_LOAD_PASS")
