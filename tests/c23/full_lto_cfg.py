"""Compile real scalar control flow into AIR v2 objects and link without C inputs."""
import pathlib
import subprocess
import sys
import tempfile

air, host = (str(pathlib.Path(s).resolve()) for s in sys.argv[1:3])

def run(*cmd):
    p = subprocess.run(cmd, text=True, capture_output=True, timeout=60)
    if p.returncode:
        raise AssertionError((cmd, p.returncode, p.stdout, p.stderr))
    return p.stdout

with tempfile.TemporaryDirectory(prefix="air-full-cfg-") as path:
    p = pathlib.Path(path)
    sources = {
        "entry": """
extern unsigned step(unsigned);
extern unsigned tweak(unsigned);
extern unsigned call_with(unsigned (*)(unsigned),unsigned);
struct Entry { unsigned short op,bits; };
struct Box { unsigned short left; struct Entry entry; unsigned short right; };
extern void copy_entry(struct Entry *,const struct Entry *);
static unsigned ref(unsigned n) {
  unsigned ans=0U;
  for(unsigned i=1U;i<=n && i<=50U;i++)
    ans+=(i%2U ? i*7U+3U : 0U-i);
  return ans + 17U;
}
int main(void) {
  for(unsigned i=0U;i<100U;i++) if(tweak(step(i))!=ref(i)) return 1;
  if(call_with(tweak,10U)!=27U) return 2;
  struct Box a,b;
  a.left=31337; a.right=437; a.entry.op=55; a.entry.bits=66;
  b.entry.op=7; b.entry.bits=4099;
  copy_entry(&a.entry,&b.entry); copy_entry(&a.entry,&a.entry);
  return a.left!=31337 || a.right!=437 || a.entry.op!=7 || a.entry.bits!=4099 ||
         b.entry.op!=7 || b.entry.bits!=4099;
}
""",
        "loop": """
static unsigned work(unsigned x) { return x * 7U + 3U; }
unsigned step(unsigned n) {
  unsigned ans=0U,i=1U;
  while (i<=n && i<=50U) {
    if (i%2U) ans += work(i);
    else ans -= i;
    ++i;
  }
  return ans;
}
""",
        "leaf": "unsigned tweak(unsigned n) { return n+17U; }\n",
        "callback": "unsigned call_with(unsigned (*f)(unsigned),unsigned n) { return f(n); }\n",
        "copy": """
struct Entry { unsigned short op,bits; };
void copy_entry(struct Entry *dest,const struct Entry *src) { *dest = *src; }
""",
    }
    exe = p/"linked"
    paths = [p/(name+".c") for name in sources]
    for src,text in zip(paths,sources.values()):
        src.write_text(text)
    run(host, "-O2", *map(str,paths), "-o", str(exe)); run(str(exe))
    objects = []
    for src,ver in zip(paths,(2,2,1,3,3)):
        obj = src.with_suffix(".o")
        run(air,"-O2","-flto=full","-c",str(src),"-o",str(obj))
        raw = p/"artifact"
        # An output argument keeps objcopy from rewriting the stamped input.
        run("objcopy","--dump-section",f".air.full.cir={raw}",str(obj),str(p/"dump-copy.o"))
        wire = raw.read_bytes()
        assert wire[:8] == b"AIROPT\x01\0"
        assert wire[24:34] == b"AIRCFULL" + ver.to_bytes(2,"little")
        src.unlink()
        objects.append(str(obj))
    for mode in ("full","thin"):
        run(air,"-O2",f"-flto={mode}",*objects,"-o",str(exe)); run(str(exe))
        body = run("objdump","-d","--disassemble=main",str(exe))
        assert "<step>" in body and "<tweak>" not in body, body
        assert " T tweak" in run("nm","-g",str(exe))
print("Source-free AIR v1/v2/v3 replay preserved joins, loops, a typed callback and an aggregate copy")
