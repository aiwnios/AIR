"""Compile v1/v2/v3 AIR objects and replay them without C sources."""
import argparse
import os
import pathlib
import re
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("aircc", type=pathlib.Path)
parser.add_argument("host", type=pathlib.Path)
parser.add_argument("--integrated-as", action="store_true")
parser.add_argument("--require-trace", action="store_true")
args = parser.parse_args()
air, host = map(lambda path: str(path.resolve()), (args.aircc, args.host))
if args.require_trace and not args.integrated_as:
    parser.error("--require-trace requires --integrated-as")

def command(cmd, env=None):
    return subprocess.run(cmd, env=env, text=True, capture_output=True, timeout=60)

def checked(cmd, p):
    if p.returncode:
        raise AssertionError((cmd, p.returncode, p.stdout, p.stderr))
    return p.stdout

def run(*cmd):
    return checked(cmd, command(cmd))

with tempfile.TemporaryDirectory(prefix="air-full-cfg-") as path:
    p = pathlib.Path(path)
    compile_env = None
    assembler_marker = p/"external-as-invoked"
    trace = False
    if args.integrated_as:
        traps = p/"forbidden-tools"
        traps.mkdir()
        as_trap = traps/"as"
        as_trap.write_text('#!/bin/sh\nprintf "%s\\n" "$0" >> "$AIR_TEST_AS_MARKER"\nexit 91\n')
        as_trap.chmod(0o755)
        for name in ("x86_64-linux-gnu-as", "x86_64-pc-linux-gnu-as"):
            (traps/name).symlink_to(as_trap)
        # Native LTO expects the default assembler spelling, even with IAS.
        # The trap must sit on PATH rather than change the assembler name.
        compile_env = dict(os.environ, PATH=str(traps)+os.pathsep+os.environ.get("PATH", ""),
                           AIRCC_AS="as", AIR_TEST_AS_MARKER=str(assembler_marker))
        trace = bool(shutil.which("strace")) and not command(
            ["strace", "-qq", "-e", "trace=execve", "-o", str(p/"probe.log"), "--", "true"]
        ).returncode
        if (args.require_trace or os.environ.get("AIR_REQUIRE_IAS_TRACE") == "1") and not trace:
            parser.error("strace unavailable or ptrace blocked")

    def air_run(*cc_args):
        cmd = [air, *(["-fintegrated-as"] if args.integrated_as else []), *cc_args]
        if trace:
            log = p/"exec.log"
            cmd = ["strace", "-f", "-qq", "-e", "trace=execve,execveat", "-o", str(log), "--", *cmd]
        result = command(cmd, compile_env)
        if assembler_marker.exists():
            raise AssertionError(("external assembler called", assembler_marker.read_text(), cc_args))
        if trace:
            text = log.read_text()
            paths = re.findall(r'\bexecve(?:at)?\((?:[^,]+,\s*)?"([^"]+)"', text)
            if not paths:
                raise AssertionError(("missing exec evidence", cmd))
            for tool in paths:
                if re.fullmatch(r"(?:[\w.+-]+-)?as(?:-\d+(?:\.\d+)*)?", pathlib.Path(tool).name):
                    raise AssertionError(("attempted external assembler exec", tool, cc_args))
        return checked(cmd, result)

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
    if args.integrated_as:
        output = p/"trap-check.o"
        probe = command([air, "-fno-integrated-as", "-c", str(paths[2]), "-o", str(output)], compile_env)
        if not probe.returncode or not assembler_marker.exists() or output.exists():
            raise AssertionError(("assembler trap failed negative control", probe.returncode, probe.stderr))
        assembler_marker.unlink()
    run(host, "-O2", *map(str,paths), "-o", str(exe)); run(str(exe))
    objects = []
    for src,ver in zip(paths,(2,2,1,3,3)):
        obj = src.with_suffix(".o")
        air_run("-O2","-flto=full","-c",str(src),"-o",str(obj))
        raw = p/"artifact"
        # An output argument keeps objcopy from rewriting the stamped input.
        run("objcopy","--dump-section",f".air.full.cir={raw}",str(obj),str(p/"dump-copy.o"))
        wire = raw.read_bytes()
        assert wire[:8] == b"AIROPT\x01\0"
        assert wire[24:34] == b"AIRCFULL" + ver.to_bytes(2,"little")
        src.unlink()
        objects.append(str(obj))
    for mode in ("full","thin"):
        air_run("-O2",f"-flto={mode}",*objects,"-o",str(exe)); run(str(exe))
        body = run("objdump","-d","--disassemble=main",str(exe))
        if mode == "full":
            # Full LTO imports multi-block integer bodies too; Thin recipes
            # stay straight-line only, so step remains a call there.
            assert "<step>" not in body and "<tweak>" not in body, body
        else:
            assert "<step>" in body and "<tweak>" not in body, body
        assert " T tweak" in run("nm","-g",str(exe))
    if args.integrated_as:
        print("Integrated assembler replay: external GNU as trapped; " +
              ("exec tracing checked" if trace else "exec tracing unavailable"))
print("Source-free AIR v1/v2/v3 replay preserved joins, loops, a typed callback and an aggregate copy")
