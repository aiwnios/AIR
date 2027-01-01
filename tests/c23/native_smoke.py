"""Build and run C from the native frontend, with external frontend paths blocked."""
import os
import shutil
from pathlib import Path
import resource
import signal
import subprocess as sp
import sys
import tempfile


def main():
    cc = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="aircc-native-") as work:
        root = Path(work)
        def run(*args, **kwargs):
            return sp.run(args, cwd=root, env=env, check=True, text=True, **kwargs)
        env = dict(os.environ, AIRCC_CLANG="/no/external/clang", CLANG="/no/external/clang")
        bin_dir = root / "forbidden"
        bin_dir.mkdir()
        for name in ("clang", "clang-23", "airc", "llvm2air.py", "llc"):
            path = bin_dir / name
            path.write_text("#!/bin/sh\nexit 97\n")
            path.chmod(0o755)
        env["PATH"] = str(bin_dir) + os.pathsep + os.environ.get("PATH", "")
        # These opt/dialect matrices check local language behavior, not
        # executable layout or linker/ABI routing. Keep the first case of
        # each fixture as an ordinary source-to-executable smoke test; the
        # remaining cases are compiled independently (including main) and
        # share a single final link. Each test still runs in a fresh process.
        # Only audited int main(void) fixtures with no other global symbols
        # (including undefined references), TLS or runtime initializers may
        # use this helper.
        pure_cases = []
        pure_seen = set()
        def pure_case(name, *args):
            if name not in pure_seen:
                pure_seen.add(name)
                run(cc, *args, "-o", name)
                run(str(root / name))
                return
            index = len(pure_cases)
            obj = f"pure-case-{index}.o"
            run(cc, *args, "-c", "-o", obj)
            pure_cases.append((name, args, obj))

        def run_pure_cases():
            if not pure_cases:
                return
            objects = [obj for _, _, obj in pure_cases]
            # Include undefined references: a grouped case must not resolve
            # any symbol from another case or the new dispatch wrapper.
            symbols = run("nm", "-A", "-g", *objects,
                          stdout=sp.PIPE).stdout
            expected = {obj: ["T", "main"] for obj in objects}
            actual = {}
            for line in symbols.splitlines():
                obj, _, symbol = line.partition(":")
                assert obj in expected and obj not in actual, symbols
                actual[obj] = symbol.split()[-2:]
            assert actual == expected, symbols
            sections = run("readelf", "-SW", *objects, stdout=sp.PIPE).stdout
            assert not any(name in sections for name in
                           (".init", ".fini", ".preinit_array", ".ctors", ".dtors",
                            ".tdata", ".tbss")), sections
            # Rename after compilation, not with -Dmain=..., so the frontend
            # sees exactly the original source and dialect's main semantics.
            entries = []
            for index, obj in enumerate(objects):
                entry = f"air_pure_case_{index}"
                run("objcopy", "--redefine-sym", f"main={entry}", obj)
                entries.append(entry)
            dispatch = "\n".join(f"extern int {entry}(void);" for entry in entries)
            cases = "\n".join(f"case {i}: return {entry}();" for i, entry in enumerate(entries))
            (root / "pure-dispatch.c").write_text(
                "#include <stdlib.h>\n" + dispatch +
                "\nint main(int argc, char **argv) {\n"
                "if (argc != 2) return 127;\n"
                "switch (atoi(argv[1])) {\n" + cases +
                "\ndefault: return 127; } }\n")
            run(cc, "-O0", "pure-dispatch.c", *objects, "-o", "pure-dispatch")
            for index, (name, args, _) in enumerate(pure_cases):
                result = sp.run([str(root / "pure-dispatch"), str(index)],
                                cwd=root, env=env, text=True, capture_output=True)
                assert result.returncode == 0, (name, args, result)

        # Member ordinals include unnamed padding and remain stable across
        # index growth, qualification and a following positional initializer.
        fields = "".join(f"int f{i};" for i in range(130))
        (root / "wide.c").write_text(
            "struct Wide { unsigned : 3;" + fields + "};\n"
            "static const struct Wide w = {.f128=7, 9, .f15=11, 13};\n"
            "int main(void) { return w.f128!=7 || w.f129!=9 || w.f15!=11 || "
            "w.f16!=13 || w.f17; }\n")
        run(cc, "-std=c23", "-O2", "wide.c", "-o", "wide")
        run(str(root / "wide"))
        explicit_printf = str(Path(__file__).with_name("frontend") / "builtin_printf.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, "-ffreestanding", "-fno-builtin", explicit_printf,
                "-o", "explicit-printf")
            rc = run(str(root / "explicit-printf"), stdout=sp.PIPE)
            assert rc.stdout == "call 7 2.50 123456789\nindirect=8\n", rc.stdout
            run(cc, "-std=c23", opt, "-ffreestanding", "-fno-builtin", "-c", explicit_printf,
                "-o", "explicit-printf.o")
            symbols = run("nm", "-u", "explicit-printf.o", stdout=sp.PIPE).stdout
            assert any(line.split() == ["U", "printf"] for line in symbols.splitlines()), symbols
            assert "__builtin_printf" not in symbols, symbols
        shared_ssa = str(Path(__file__).with_name("frontend") / "shared_air_ssa.c")
        shared_licm = str(Path(__file__).with_name("frontend") / "shared_air_licm.c")
        fe = env.get("AIRC23_FE", str(Path(cc).with_name("airc23-fe")))
        # CIR dumps are raw and do not enforce codegen target restrictions.
        # For actual emission, report the x87 restriction before trying to
        # open an output path, and still legalize when x87 is enabled.
        (root / "cir-gates.c").write_text(
            "long double x87_add(long double x) { return x + 1.25L; }\n")
        ir = run(fe, "--emit-cir", "-mno-80387", "cir-gates.c", "-o", "-",
                 stdout=sp.PIPE).stdout
        assert ir.startswith("c23-cir 1\n") and "f80" in ir, ir
        rejected = sp.run([fe, "--emit-air-asm", "-mno-80387", "cir-gates.c",
                           "-o", "missing/out.s"], cwd=root, env=env,
                          text=True, capture_output=True)
        assert rejected.returncode and "x87 return disabled for x87_add" in rejected.stderr, rejected.stderr
        assert "missing/out.s" not in rejected.stderr, rejected.stderr
        assembly = run(fe, "--emit-air-asm", "cir-gates.c", "-o", "-",
                       stdout=sp.PIPE).stdout
        assert ".Lc23_x87_add" in assembly, assembly
        def pass_listing(command, source, *flags):
            # Test the individual SSA and LICM contracts without the newer
            # competing CFG pass consuming the same candidates first. The
            # default pipeline is exercised by the executable checks below.
            run(*command, "-std=gnu23", "-fverbose-asm", "--no-air-cfg-thread", *flags,
                source, "-o", "shared-passes.s")
            return (root / "shared-passes.s").read_text()
        def ssa_folded(listing, name):
            return any(line.startswith(f"\t# AIR SSA {name}:") and "folds=0" not in line
                       for line in listing.splitlines())
        for command in ((cc, "-S"), (fe, "--emit-air-asm")):
            for opt in ("-O0", "-Og", "-Os", "-Oz"):
                listing = pass_listing(command, shared_ssa, "-O2", opt)
                assert "# AIR SSA" not in listing and "# AIR LICM" not in listing, (command, opt)
            for opt in ("-O", "-O1"):
                listing = pass_listing(command, shared_ssa, opt)
                assert "# AIR SSA" not in listing and "# AIR LICM" not in listing, (command,opt)
                # O1's default is scoped C promotion, not shared AIR SSA.
                # Explicit O1 SSA remains bounded to small leaves.
                listing = pass_listing(command, shared_ssa, opt, "--air-global-ssa")
                assert ssa_folded(listing, "small_leaf"), listing
                for omitted in ("across", "large_leaf", "noipa_leaf", "opaque_asm", "observable"):
                    assert f"# AIR SSA {omitted}:" not in listing, listing
                assert "# AIR LICM" not in listing, listing
            for opt in ("-O2", "-O3"):
                listing = pass_listing(command, shared_ssa, opt)
                assert ssa_folded(listing, "across") and ssa_folded(listing, "large_leaf"), listing
                for omitted in ("noipa_leaf", "opaque_asm", "observable"):
                    assert f"# AIR SSA {omitted}:" not in listing, listing
                listing = pass_listing(command, shared_licm, opt)
                assert ("# AIR LICM loop_invariant: hoists=" in listing and
                        "# AIR LICM loop_invariant: hoists=0" not in listing), listing
                assert "# AIR LICM observed_loop" not in listing, listing
            listing = pass_listing(command, shared_licm, "-O2",
                                   "--air-global-ssa", "--no-air-global-ssa")
            assert "# AIR SSA" not in listing and "# AIR LICM loop_invariant: hoists=" in listing and "# AIR LICM loop_invariant: hoists=0" not in listing, listing
            listing = pass_listing(command, shared_ssa, "-O2",
                                   "--no-air-global-ssa", "--air-global-ssa",
                                   "--air-licm", "--no-air-licm")
            assert ssa_folded(listing, "across") and "# AIR LICM" not in listing, listing
            listing = pass_listing(command, shared_licm, "-O2",
                                   "--no-air-licm", "--air-licm")
            assert "# AIR LICM loop_invariant: hoists=" in listing and "# AIR LICM loop_invariant: hoists=0" not in listing, listing
            listing = pass_listing(command, shared_licm, "-O1",
                                   "--air-licm", "--no-air-licm")
            assert "# AIR LICM" not in listing, listing
            rejected = sp.run([*command, "-O1", "--no-air-licm", "--air-licm",
                               shared_licm, "-o", "shared-passes.s"],
                              cwd=root, env=env, text=True, capture_output=True)
            assert rejected.returncode and "--air-licm requires -O2 or -O3" in rejected.stderr, rejected.stderr
            for skipped in (("-g",), ("-fasynchronous-unwind-tables",),
                            ("-fno-pie", "-mcmodel=kernel")):
                listing = pass_listing(command, shared_licm, "-O2", *skipped)
                assert "# AIR SSA" not in listing and "# AIR LICM" not in listing, skipped
        for opt in ("-O0", "-O1", "-O2", "-O3"):
            run(cc, opt, "-std=gnu23", shared_ssa, "-o", "shared-air-ssa")
            run(str(root / "shared-air-ssa"))
            run(cc, opt, "-std=gnu23", shared_licm, "-o", "shared-air-licm")
            run(str(root / "shared-air-licm"))
        attr_query = str(Path(__file__).with_name("frontend") / "has_attribute.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, "-Wno-attributes", attr_query, "-o", "has-attribute")
            run(str(root / "has-attribute"))
        for query, diagnostic in (
            ("reproducible(1)", "expected 0"),
            ("section(3)", "requires an ordinary string literal"),
            ("not_an_attribute", "unknown or unsupported attribute"),
        ):
            (root / "bad-has-attribute.c").write_text(
                f"int f(void) [[reproducible]]; "
                f"int g(void) {{ return __builtin_has_attribute(f, {query}); }}")
            result = sp.run([cc, "-std=gnu23", "-fsyntax-only", "bad-has-attribute.c"],
                            cwd=root, env=env, text=True, capture_output=True)
            assert result.returncode and diagnostic in result.stderr, result.stderr
        (root / "effect-placement.c").write_text(
            "[[reproducible]];\n"
            "[[unsequenced]] int a(void), b(void);\n"
            "int [[reproducible]] data[2];\n"
            "int (* [[unsequenced]] fp)(void);\n"
            "int c [[reproducible]](void);\n"
            "void body(void) { [[unsequenced]]; [[reproducible]] label:; }\n"
            "typedef int fn(void);\n"
            "extern fn [[reproducible]] valid;\n"
            "int (*valid_ptr)(void) [[unsequenced]];\n"
            "[[gnu::reproducible]] int vendor(void);\n"
            "int obj [[reproducible]];\n"
            "static_assert(__builtin_has_attribute(valid, reproducible));\n"
            "static_assert(__builtin_has_attribute(*valid_ptr, unsequenced));\n"
            "static_assert(__builtin_has_attribute(vendor, reproducible));\n"
            "static_assert(!__builtin_has_attribute(c, reproducible));\n"
            "static_assert(!__builtin_has_attribute(a, unsequenced));\n"
        )
        placements = [cc, "-std=c23", "-fsyntax-only", "effect-placement.c"]
        result = sp.run(placements + ["-pedantic-errors"], cwd=root, env=env,
                        text=True, capture_output=True)
        assert result.returncode, result.stderr
        for line in range(1, 7):
            diags = [msg for msg in result.stderr.splitlines() if f"effect-placement.c:{line}:" in msg]
            assert sum(": error:" in msg for msg in diags) == (2 if line == 2 else 1), result.stderr
        assert sum(": warning:" in msg for msg in result.stderr.splitlines()) == 2, result.stderr
        assert not any(f"effect-placement.c:{line}:" in result.stderr for line in range(7, 11)), result.stderr
        run(*placements, "-pedantic-errors", "-Wno-attributes")
        result = sp.run(placements + ["-Werror"], cwd=root, env=env, text=True, capture_output=True)
        assert result.returncode and "attribute only applies to function types" in result.stderr, result.stderr
        (root / "number.h").write_text("#define N 42\n")
        (root / "calc.c").write_text(
            '#include "number.h"\n'
            'int answer(int x) { int v = N; return x < 0 ? v + x : v - x; }\n'
        )
        (root / "main.c").write_text(
            'int answer(int);\n'
            'int main(void) { return answer(-2) != 40 || answer(7) != 35; }\n'
        )
        pre = run(cc, "-std=c23", "-E", "calc.c", stdout=sp.PIPE)
        assert "v = 42" in pre.stdout, pre.stdout
        run(cc, "-std=c23", "-fsyntax-only", "calc.c")
        run(cc, "-std=c23", "-S", "calc.c", "-o", "calc.s")
        assert (root / "calc.s").stat().st_size
        run(cc, "-std=c23", "-c", "calc.c", "-o", "calc.o")
        run(cc, "-std=c23", "main.c", "calc.o", "-o", "program")
        run(str(root / "program"))
        # Grow file ordinary/tag/linkage namespaces and a nested scope;
        # references, redeclarations, shadowing and full-hash collisions all
        # must retain the exact original bindings after multiple reindexes.
        binding_names = [
            f"struct tag_{i} {{ int v; }}; typedef struct tag_{i} alias_{i}; "
            f"extern int symbol_{i};"
            for i in range(520)
        ]
        binding_names += [
            "int symbol_0 = 7; int symbol_519 = 13;",
            "int collision_key_a4cb3a2e0dcf74af = 17;",
            "int collision_key_b6abb05df554b85e = 23;",
            "int main(void) {",
            "  alias_0 first = {symbol_0}; alias_519 last = {symbol_519};",
            "  int seen;",
            "  {",
            "    struct tag_0 { int x; int y; };",
            "    typedef struct tag_0 local_tag; local_tag shadow = {2, 3};",
            "    extern int symbol_0;",
        ]
        binding_names.extend(f"    enum {{ local_{i} = {i} }};" for i in range(260))
        binding_names += [
            "    seen = shadow.y + symbol_0 + local_0 + local_259;",
            "  }",
            "  return first.v + last.v + seen +",
            "         collision_key_a4cb3a2e0dcf74af + collision_key_b6abb05df554b85e != 329;",
            "}",
        ]
        (root/"bindings.c").write_text("\n".join(binding_names) + "\n")
        run(cc,"-std=c23","-O2","bindings.c","-o","bindings")
        run(str(root / "bindings"))
        # Exact alternative punctuator spellings still match at the parser
        # and preprocessor boundaries, including the longer %:%: prefix.
        (root/"digraph.c").write_text(
            "%:define PASTE(a,b) a %:%: b\n"
            "int PASTE(ma,in)(void) <% int a<:2:> = <% 7, 11 %>; "
            "return a<:0:> + a<:1:> != 18; %>\n"
        )
        run(cc,"-std=c23","digraph.c","-o","digraph")
        run(str(root / "digraph"))
        (root/"builtin-abort.c").write_text(
            "int main(int n,char **v) { if (n>1) __builtin_abort(); return 0; }")
        def no_core():
            resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
        for opt in ("-O0","-O2"):
            run(cc,"-std=c23",opt,"-fno-builtin","builtin-abort.c","-o","builtin-abort")
            run(str(root/"builtin-abort"))
            aborted=sp.run([str(root/"builtin-abort"),"abort"],cwd=root,env=env,
                           preexec_fn=no_core,capture_output=True)
            assert aborted.returncode == -signal.SIGABRT, aborted
            run(cc,"-std=c23",opt,"-ffreestanding","-fno-builtin","-c",
                "builtin-abort.c","-o","builtin-abort.o")
            undefined=run("nm","-u","builtin-abort.o",stdout=sp.PIPE).stdout
            assert any(line.split()==["U","abort"] for line in undefined.splitlines()), undefined
            ir=run(cc,"-std=c23",opt,"--emit-cir","builtin-abort.c","-o","-",
                   stdout=sp.PIPE).stdout
            assert "call @abort\n  unreachable" in ir, ir
        (root / "async-frame.c").write_text("""
extern int trace(void);
int bridge(int n, int early) {
    if (early) return 7;
    volatile int a[n];
    a[1] = 19;
    return trace() + a[1];
}
""")
        (root / "async-host.c").write_text(r"""
#include <unwind.h>
#include <stdio.h>
extern int bridge(int,int);
static _Unwind_Reason_Code count(struct _Unwind_Context *c, void *p) {
    ++*(int*)p;
    return _URC_NO_REASON;
}
int trace(void) { int n=0; _Unwind_Backtrace(count,&n); return n; }
int main(void) {
    if (bridge(3,1)!=7) return 1;
    printf("%d\n",bridge(64,0));
    return 0;
}
""")
        run("gcc", "-c", "async-host.c", "-o", "async-host.o")
        results = []
        for driver in ("gcc",cc):
            run(driver,"-O2","-fasynchronous-unwind-tables","-c","async-frame.c","-o","async-frame.o")
            rows = run("readelf","--debug-dump=frames","async-frame.o",stdout=sp.PIPE).stdout
            assert "FDE" in rows and "rbp" in rows and "rsp" in rows, rows
            run("gcc","async-host.o","async-frame.o","-o","async-frame")
            results.append(int(run(str(root/"async-frame"),stdout=sp.PIPE).stdout))
        assert results[0] == results[1] and results[0] >= 24, results
        run(cc,"-fasynchronous-unwind-tables","-fno-asynchronous-unwind-tables",
            "-c","async-frame.c","-o","no-async-frame.o")
        assert ".eh_frame" not in run("readelf","-SW","no-async-frame.o",stdout=sp.PIPE).stdout
        (root / "asm-alias.c").write_text(r"""
static int base_func(void){return 173;}
int use(void) {
  int base_func=9;
  int alias(void);
  __asm__ volatile(".weak alias\n.set alias, base_func");
  return alias()+base_func;
}
int main(void){return use()!=182;}
""")
        (root / "asm-tied-aggregate.c").write_text("""
struct S { unsigned long addr; };
static unsigned long gets(struct S s) {
  unsigned long out;
  __asm__ volatile("" : "=r"(out) : "0"(s));
  return out;
}
static struct S rvalue(void){return (struct S){0x1234567822334455ul};}
int main(void){
  unsigned long out;
  __asm__ volatile("" : "=r"(out) : "0"(rvalue()));
  return gets((struct S){0x9988776655443322ul})!=0x9988776655443322ul ||
         out!=0x1234567822334455ul;
}
""")
        for driver in ("gcc",cc):
            for fixture in ("asm-alias","asm-tied-aggregate"):
                run(driver,"-O0",fixture+".c","-o",fixture)
                run(str(root/fixture))
        alloca_fixture = Path(__file__).with_name("frontend")
        run("gcc", "-c", str(alloca_fixture/"gnu_alloca_host.c"), "-o", "alloca-host.o")
        for driver in ("gcc",cc):
            for opt in ("-O0","-O2"):
                run(driver,"-std=gnu11",opt,"-c",str(alloca_fixture/"gnu_alloca_candidate.c"),
                    "-o","alloca-gate.o")
                external = run("nm","-u","alloca-gate.o",stdout=sp.PIPE).stdout
                assert not any(line.split()[-1]=="alloca" for line in external.splitlines()), external
                run("gcc","alloca-host.o","alloca-gate.o","-o","alloca-gate")
                run(str(root/"alloca-gate"))
        (root/"alloca-off.c").write_text(
            "void *alloca(unsigned long n); void *f(unsigned long n) { return alloca(n); }")
        for mode in ("-fno-builtin","-fno-builtin-alloca","-ffreestanding","-std=c17"):
            run(cc,"-std=gnu11",mode,"-c","alloca-off.c","-o","alloca-off.o")
            assert "U alloca" in run("nm","-u","alloca-off.o",stdout=sp.PIPE).stdout
        (root/"alloca-defined.c").write_text("""
void *alloca(unsigned long);
int main(void) { return alloca(7)!=(void*)77; }
void *alloca(unsigned long n) { return (void*)(n+70); }
""")
        run(cc,"-std=gnu11","alloca-defined.c","-o","alloca-defined")
        run(str(root/"alloca-defined"))
        reuse_fixture = Path(__file__).with_name("frontend") / "asm_unused_input_call.c"
        for driver in ("gcc",cc):
            run(driver,"-std=gnu11","-O0","-mno-red-zone",str(reuse_fixture),
                "-o","asm-unused-input-call")
            sp.run([str(root/"asm-unused-input-call")],cwd=root,
                   env={"PATH":"/usr/bin:/bin"},check=True)
        metadata = Path(__file__).with_name("frontend") / "asm_metadata_macro.c"
        for driver in ("gcc",cc):
            run(driver,"-std=gnu11","-c",str(metadata),"-o","asm-metadata.o")
            section = run("readelf","-x","metadata_note","asm-metadata.o",stdout=sp.PIPE).stdout
            assert "01332211" in section, section
        for asm in (r'".macro nested\n nop\n.endm\nnested\n.purgem nested"',
                    r'".pushsection executable_side,\"ax\"\n.macro nested\n.long 1\n.endm\nnested\n.purgem nested\n.popsection"',
                    r'".pushsection data_side,\"a\"\n.macro nested\n.popsection\n.endm\nnested\n.purgem nested"'):
            (root/"bad-asm-meta.c").write_text("void f(void){ __asm__(" + asm + "); }")
            bad = sp.run([cc,"-c","bad-asm-meta.c"],cwd=root,env=env,capture_output=True,text=True)
            assert bad.returncode and "metadata" in bad.stderr,bad.stderr
        extract_fixture = Path(__file__).with_name("frontend") / "extract_return_address.c"
        for driver in ("gcc",cc):
            for level in ("-O0","-O2"):
                run(driver,"-std=gnu11",level,str(extract_fixture),"-o","extract-return-address")
                run(str(root/"extract-return-address"))
        unroll_fixture = Path(__file__).with_name("frontend") / "gnu_unroll_loops.c"
        for driver in ("gcc",cc):
            for level in ("-O0","-O1","-O2","-O3"):
                run(driver,"-std=gnu11",level,"-funroll-loops",str(unroll_fixture),"-o","gnu-unroll")
                run(str(root/"gnu-unroll"))
        def unroll_cir(*args):
            return run(cc,"--emit-cir","-o","-",*args,str(unroll_fixture),stdout=sp.PIPE).stdout
        normal = unroll_cir("-O2","-fno-unroll-loops")
        expanded = unroll_cir("-O2","-funroll-loops")
        reset = unroll_cir("-O2","-funroll-loops","-fno-unroll-loops")
        def body(cir, name):
            return cir.split("function @" + name + "(",1)[1].split("\n}",1)[0]
        for name in ("exact","descending_exact","indexed","near_upper","near_lower","copied","pinned"):
            assert "branch " in body(normal,name) and "branch " not in body(expanded,name), name
        for cir in (normal,expanded):
            assert "@pinned" in body(cir,"keep_call")
            for name in ("copied","shared","live"):
                assert "call " not in body(cir,name), name
        assert body(expanded,"copied").count("ptradd ") == 4
        # The cheap Tier-1 96-node budget is shared across nested calls,
        # a sibling and the caller. Only one indexed expansion fits, plus
        # the small final loop. Tier 2+ uses the larger 2048-node budget.
        cheap_normal = unroll_cir("-O1","-fno-unroll-loops")
        cheap_expanded = unroll_cir("-O1","-funroll-loops")
        assert body(cheap_normal,"shared").count("branch ") == 5
        assert body(cheap_expanded,"shared").count("branch ") == 3
        assert body(cheap_expanded,"shared").count("ptradd ") == 7
        assert body(normal,"shared").count("branch ") == 5
        assert body(normal,"shared").count("ptradd ") == 4
        for aggressive_expanded in (expanded, unroll_cir("-O3","-funroll-loops")):
            assert body(aggressive_expanded,"shared").count("branch ") == 0
            assert body(aggressive_expanded,"shared").count("ptradd ") == 16
        # The early return keeps its loop. Only the nested tail call expands.
        assert body(expanded,"live").count("ptradd ") == 5
        assert body(expanded,"blocked").count("branch ") == 1
        assert body(expanded,"resume").count("branch ") == 1
        assert body(expanded,"resume").count("ptradd ") == 5
        for name in ("escape","dynamic","volatile_loop","atomic_loop","side_exit","calls_loop",
                     "asm_loop","returns_twice","cleanup_loop","overflow_shape","too_big"):
            assert "branch " in body(expanded,name), name
        assert normal == reset
        # Plain -O0 still disables bounded unrolling. An explicit override
        # opts in at any level, and the final positive/negative flag wins.
        o0_off = unroll_cir("-O0","-fno-unroll-loops")
        o0_on = unroll_cir("-O0","-funroll-loops")
        assert unroll_cir("-O0") == o0_off
        assert "branch " in body(o0_off,"exact") and "branch " not in body(o0_on,"exact")
        assert unroll_cir("-O0","-funroll-loops","-fno-unroll-loops") == o0_off
        assert unroll_cir("-O0","-fno-unroll-loops","-funroll-loops") == o0_on
        assert "branch " in body(unroll_cir("-O2","-funroll-loops","-fasynchronous-unwind-tables"),"exact")
        peel_fixture = Path(__file__).with_name("frontend") / "gnu_peel_loops.c"
        for driver in ("gcc",cc):
            for level in ("-O0","-O2"):
                run(driver,"-std=gnu11",level,"-fpeel-loops",str(peel_fixture),"-o","gnu-peel")
                run(str(root/"gnu-peel"))
        plain = run(cc,"--emit-cir","-o","-","-fno-peel-loops",str(peel_fixture),stdout=sp.PIPE).stdout
        peeled = run(cc,"--emit-cir","-o","-","-fpeel-loops",str(peel_fixture),stdout=sp.PIPE).stdout
        no_peel = run(cc,"--emit-cir","-o","-","-fpeel-loops","-fno-peel-loops",
                      str(peel_fixture),stdout=sp.PIPE).stdout
        def peel_body(cir, name):
            return cir.split("function @" + name + "(",1)[1].split("\n}",1)[0]
        assert peel_body(peeled,"exact").count("call @capture") == 4
        assert peel_body(plain,"exact").count("call @capture") == 2
        assert peel_body(peeled,"exact").count("branch ") == 2
        assert peel_body(plain,"fallback") == peel_body(peeled,"fallback")
        assert plain == no_peel
        trace_fixture = Path(__file__).with_name("frontend") / "gnu_tracer.c"
        for driver in ("gcc",cc):
            for level in ("-O0","-O2"):
                run(driver,"-std=gnu11",level,"-ftracer",str(trace_fixture),"-o","gnu-trace")
                run(str(root/"gnu-trace"))
        original = run(cc,"--emit-cir","-o","-","-fno-tracer",str(trace_fixture),stdout=sp.PIPE).stdout
        traced = run(cc,"--emit-cir","-o","-","-ftracer",str(trace_fixture),stdout=sp.PIPE).stdout
        trace_off = run(cc,"--emit-cir","-o","-","-ftracer","-fno-tracer",
                        str(trace_fixture),stdout=sp.PIPE).stdout
        def trace_body(cir, name):
            return cir.split("function @" + name + "(",1)[1].split("\n}",1)[0]
        assert trace_body(original,"traced").count("return ") == 1
        assert trace_body(traced,"traced").count("return ") == 2
        assert trace_body(traced,"traced").count("jump ") < trace_body(original,"traced").count("jump ")
        assert trace_body(original,"fallback") == trace_body(traced,"fallback")
        assert original == trace_off
        (root / "plain-char.c").write_text(
            "int main(void) { char x = 255; return ((int)x > 0) != EXPECT; }"
        )
        for flag, expect in (("-fsigned-char", "0"), ("-funsigned-char", "1")):
            run(cc, flag, "-D", f"EXPECT={expect}", "plain-char.c", "-o", "plain-char")
            run(str(root / "plain-char"))
        bitfields = str(Path(__file__).with_name("frontend") / "bitfield_dialect.c")
        dialects = (
            ((), 0, 0),
            (("-funsigned-bitfields",), 1, 0),
            (("-funsigned-char", "-funsigned-bitfields"), 1, 1),
            (("-funsigned-char", "-funsigned-bitfields", "-fsigned-bitfields"), 0, 1),
            (("-fno-signed-bitfields",), 1, 0),
            (("-fno-signed-bitfields", "-fno-unsigned-bitfields"), 0, 0),
        )
        for opt in ("-O0", "-O2"):
            for flags, uns, uc in dialects:
                pure_case("bitfield-dialect", "-std=c23", opt, *flags,
                          f"-DEXPECT_BITFIELD_UNSIGNED={uns}", f"-DCHAR_UNSIGNED={uc}", bitfields)
        enum_sources = Path(__file__).with_name("frontend")
        enum_definition = str(enum_sources / "gnu_short_enums_def.c")
        enum_use = str(enum_sources / "gnu_short_enums_use.c")
        enum_layouts = (
            ((), 0),
            (("-fshort-enums",), 1),
            (("-fshort-enums", "-fno-short-enums"), 0),
            (("-fno-short-enums", "-fshort-enums"), 1),
        )
        for flags, short in enum_layouts:
            for provider, consumer in ((cc, "gcc"), ("gcc", cc)):
                run(provider, "-std=c23", *flags, "-c", enum_definition, "-o", "enum-def.o")
                run(consumer, "-std=c23", *flags, f"-DSHORT={short}", enum_use,
                    "enum-def.o", "-o", "enum-abi")
                run(str(root / "enum-abi"))
        const_switch = str(Path(__file__).with_name("frontend") / "constant_switch_asm.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu11", opt, const_switch, "-o", "const-switch")
            run(str(root / "const-switch"))
        switch_dispatch = str(Path(__file__).with_name("frontend") / "switch_dispatch.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, "-w", switch_dispatch, "-o", "switch-dispatch")
            run(str(root / "switch-dispatch"))
            ir = run(cc, "-std=gnu23", opt, "-w", "--emit-cir", switch_dispatch,
                     "-o", "-", stdout=sp.PIPE).stdout
            assert ir.count("  switch %") == (6 if opt == "-O2" else 0), ir
        kernel_switch = run(cc, "-std=gnu23", "-O2", "-w", "-fno-pie", "-mcmodel=kernel",
                            "--emit-cir", switch_dispatch, "-o", "-", stdout=sp.PIPE).stdout
        assert "  switch %" not in kernel_switch, kernel_switch
        local_forward = str(Path(__file__).with_name("frontend") / "local_store_forward.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, local_forward, "-o", "local-store-forward")
            run(str(root / "local-store-forward"))
        entry_local = str(Path(__file__).with_name("frontend") / "local_entry_promotion.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu11", opt, entry_local, "-o", "local-entry-promotion")
            run(str(root / "local-entry-promotion"))
            shape = run("objdump", "-d", "--disassemble=promoted_select",
                        "local-entry-promotion", stdout=sp.PIPE).stdout
            assert "<promoted_select>:" in shape, shape
            ops = [line.split("\t")[-1] for line in shape.splitlines() if "\t" in line]
            stack_moves = [op for op in ops if op.startswith("mov")
                           and ("(%rbp)" in op or "(%rsp)" in op)]
            assert bool(stack_moves) == (opt == "-O0"), shape
        remat = str(Path(__file__).with_name("frontend") / "fixed_frame_rematerialization.c")
        for flags in (("-O0",), ("-O2",), ("-O2","-g","-fasynchronous-unwind-tables")):
            run(cc, "-std=gnu23", *flags, remat, "-o", "fixed-frame-remat")
            run(str(root / "fixed-frame-remat"))
            if flags != ("-O2",): continue
            shape = run("objdump", "-d", "--no-show-raw-insn", "--disassemble=fixed_frame_probe",
                        "fixed-frame-remat", stdout=sp.PIPE).stdout
            addresses = [line.split("(%rbp),%")[0].split()[-1]
                         for line in shape.splitlines() if "lea" in line and "(%rbp),%" in line]
            assert any(addresses.count(addr) >= 2 for addr in addresses), shape
            # Each true branch must retain its store, and the join must
            # reload the same slot instead of just returning a saved GPR.
            for variant in ("direct", "cast", "member"):
                func = f"volatile_frame_{variant}"
                shape = run("objdump", "-d", "--no-show-raw-insn",
                            f"--disassemble={func}", "fixed-frame-remat", stdout=sp.PIPE).stdout
                ops = [line.split("\t")[-1].split() for line in shape.splitlines() if "\t" in line]
                moves = [op[1].split(",") for op in ops if len(op) == 2 and op[0].startswith("mov")]
                stores = {dst for src, dst in (m for m in moves if len(m) == 2)
                          if src.startswith("%") and dst.startswith("(")}
                # The changing branch writes the long value 20. It may now
                # use a qword immediate store instead of materializing a GPR.
                stores.update(args.split(",", 1)[1] for op, args in
                              (row for row in ops if len(row) == 2)
                              if op == "movq" and args.startswith(("$0x14,(", "$20,(")))
                reloads = {src for src, dst in (m for m in moves if len(m) == 2)
                           if dst.startswith("%") and src.startswith("(")}
                assert stores & reloads, shape
            bf_shape = run("objdump", "-d", "--no-show-raw-insn",
                           "--disassemble=volatile_bitfield_pair", "fixed-frame-remat",
                           stdout=sp.PIPE).stdout
            bf_loads = [line for line in bf_shape.splitlines()
                        if "\t" in line and "movzb" in line.split("\t")[-1]]
            assert len(bf_loads) >= 2, bf_shape
        fallthrough = str(Path(__file__).with_name("frontend") / "branch_fallthrough.c")
        for opt in ("-O0", "-O2"):
            flags = ("-std=gnu23", opt, "-g", "-fasynchronous-unwind-tables", "-fPIC")
            run(cc, *flags, fallthrough, "-o", "branch-fallthrough")
            run(str(root / "branch-fallthrough"))
        run(cc, *flags, "-c", fallthrough, "-o", "branch-fallthrough.o")
        probe = run("objdump", "-d", "--disassemble=branch_probe", "branch-fallthrough.o",
                    stdout=sp.PIPE).stdout
        assert "\tjmp" not in probe, probe  # Optimized true edge must not need a trampoline.
        tied_width = str(Path(__file__).with_name("frontend") / "asm_tied_width.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu11", opt, tied_width, "-o", "asm-tied-width")
            run(str(root / "asm-tied-width"))
        (root / "float-c23-format.c").write_text("""
#include <float.h>
static_assert(__STDC_VERSION_FLOAT_H__ == 202311L);
static_assert(FLT_IS_IEC_60559 && DBL_IS_IEC_60559 && LDBL_IS_IEC_60559);
static_assert(FLT_RADIX == 2 && FLT_MANT_DIG == 24 && DBL_MANT_DIG == 53 && LDBL_MANT_DIG == 64);
int main(void) {
    float f = 1.0f;
    double d = 1.0;
    long double l = 1.0L;
    const unsigned char *a = (const unsigned char *)&f;
    const unsigned char *b = (const unsigned char *)&d;
    const unsigned char *c = (const unsigned char *)&l;
    return a[2] != 128 || a[3] != 63 || b[6] != 240 || b[7] != 63 ||
           c[7] != 128 || c[8] != 255 || c[9] != 63;
}
""")
        for driver in (cc, "gcc"):
            run(driver, "-std=c23", "-pedantic-errors", "float-c23-format.c", "-o", "float-format")
            run(str(root / "float-format"))
        (root / "float-c17-format.c").write_text("""
#include <float.h>
#if defined(FLT_IS_IEC_60559) || defined(DBL_IS_IEC_60559) || defined(LDBL_IS_IEC_60559) || defined(__STDC_VERSION_FLOAT_H__)
#error C23 header macros must not leak into older modes
#endif
int declaration;
""")
        for driver in (cc, "gcc"):
            run(driver, "-std=c17", "-pedantic-errors", "-fsyntax-only", "float-c17-format.c")
        for first, second in (("math.h", "float.h"), ("float.h", "math.h")):
            (root / "float-and-math.c").write_text(
                f"#include <{first}>\n#include <{second}>\nfloat data[]={{INFINITY,NAN}};")
            checked = run(cc, "-std=c23", "-pedantic-errors", "-fsyntax-only",
                          "float-and-math.c", stderr=sp.PIPE)
            assert "redefined" not in checked.stderr, checked.stderr
        (root / "classify-nan.c").write_text("""
#if !__has_builtin(__builtin_isnan)
#error missing feature query
#endif
static_assert(__builtin_isnan(__builtin_nanf("")));
static_assert(!__builtin_isnan(__builtin_huge_val()));
volatile float fs[] = { -0.0f, __builtin_nansf("9") };
volatile double ds[] = { __builtin_inf(), __builtin_nan("8") };
volatile long double ls[] = { __builtin_nansl("7"), -__builtin_infl(), 1.0L };
int main(void) {
    int i=0;
    if (__builtin_isnan(fs[i++]) || !__builtin_isnan(fs[i++]) || i!=2) return 1;
    if (__builtin_isnan(ds[0]) || !__builtin_isnan(ds[1])) return 2;
    if (!__builtin_isnan(ls[0]) || __builtin_isnan(ls[1]) || __builtin_isnan(ls[2])) return 3;
    return 0;
}
""")
        run(cc, "-std=c23", "-pedantic-errors", "classify-nan.c", "-o", "classify-nan")
        run(str(root / "classify-nan"))
        (root / "aggregate-padding.c").write_text("""
struct Bits { unsigned char low:1; unsigned char :3; unsigned char high:1; };
struct Pair { struct Bits bits[2]; unsigned num; };
union Choice { struct Bits bits; unsigned char all; };
struct Aligned { _Alignas(32) unsigned char tag; };
int main(void) {
    struct Pair p;
    union Choice u;
    struct Aligned tail;
    __builtin_memset(&p, 255, sizeof(p));
    __builtin_memset(&u, 255, sizeof(u));
    __builtin_memset(&tail, 255, sizeof(tail));
    unsigned calls = 0;
    __builtin_clear_padding((++calls, &p));
    __builtin_clear_padding(&u);
    __builtin_clear_padding(&tail);
    unsigned char *b = (unsigned char *)&p;
    if (calls != 1 || b[0] != 17 || b[1] != 17 || b[2] || b[3]) return 1;
    if (p.num != ~0u || u.all != 255 || tail.tag != 255) return 2;
    b = (unsigned char *)&tail;
    for (unsigned i=1;i<sizeof(tail);++i) if(b[i]) return 3;
    return 0;
}
""")
        run(cc, "-std=c23", "aggregate-padding.c", "-o", "aggregate-padding")
        run(str(root / "aggregate-padding"))
        (root / "malloc-builtin.c").write_text("""
#if !__has_builtin(__builtin_malloc)
#error missing builtin feature query
#endif
extern void free(void *);
int main(void) {
    unsigned size = 8;
    unsigned char *p = __builtin_malloc(size++);
    if (!p || size != 9) return 1;
    p[7] = 37;
    int bad = p[7] != 37;
    free(p);
    return bad;
}
""")
        run(cc, "-std=c23", "malloc-builtin.c", "-o", "malloc-builtin")
        run(str(root / "malloc-builtin"))
        (root / "alignof-expression.c").write_text(
            "struct A { char pad; alignas(int) char member; } a;\n"
            "static_assert(alignof(a.member) == alignof(int));\n")
        run(cc, "-std=c23", "-fsyntax-only", "alignof-expression.c")
        checked = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only",
                          "alignof-expression.c"], cwd=root, env=env, capture_output=True, text=True)
        assert checked.returncode and "ISO C does not allow alignof(expression)" in checked.stderr, checked
        constexpr_compound = str(Path(__file__).with_name("frontend") / "constexpr_compound.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, constexpr_compound, "-o", "constexpr-compound")
            run(str(root / "constexpr-compound"))
        for code in (
            "float f(void) { return (constexpr float){0x1.ffffffp0}; }",
            "int f(int x) { return (constexpr int){x}; }",
            "struct A { float x; }; const struct A *a = &(constexpr struct A){0x1.ffffffp0};",
        ):
            (root / "bad-constexpr-compound.c").write_text(code)
            bad = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only",
                          "bad-constexpr-compound.c"], cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and ("representable" in bad.stderr or "constant" in bad.stderr), bad
        float_bits = str(Path(__file__).with_name("frontend") / "floating_special_bits.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, float_bits, "-o", "floating-special-bits")
            run(str(root / "floating-special-bits"))
        for code in (
            'constexpr float x=__builtin_nans("0x1234");',
            'constexpr double x=__builtin_nansf("0x1234");',
            'constexpr long double x=__builtin_nans("0x1234");',
            'float x=__builtin_nansf("not-a-payload");',
        ):
            (root / "bad-floating-special.c").write_text(code)
            bad = sp.run([cc, "-std=c23", "-fsyntax-only", "bad-floating-special.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and ("representable" in bad.stderr or "payload" in bad.stderr), bad
        complex_equality = str(Path(__file__).with_name("frontend") / "complex_equality.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, complex_equality, "-o", "complex-equality")
            run(str(root / "complex-equality"))
        complex_truth = str(Path(__file__).with_name("frontend") / "complex_truth.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c99", "-pedantic-errors", opt, complex_truth, "-o", "complex-truth")
            run(str(root / "complex-truth"))
        truth_flow = run(cc, "-std=c99", "--emit-cir", "-o", "-", complex_truth, stdout=sp.PIPE)
        truth_reads = truth_flow.stdout.split("function @complex_truth_reads(", 1)[1].split("\n}", 1)[0]
        assert truth_reads.count("load f32 volatile") == 2, truth_reads
        complex_abi = str(Path(__file__).with_name("frontend") / "complex_abi.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, "-DABI_CALLEE", "-c", complex_abi, "-o", "complex-callee.o")
            run(cc, "-std=c23", opt, complex_abi, "complex-callee.o", "-o", "complex-abi")
            run(str(root / "complex-abi"))
        complex_multiply = str(Path(__file__).with_name("frontend") / "complex_multiply.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, complex_multiply, "-o", "complex-multiply")
            run(str(root / "complex-multiply"))
        complex_source = str(Path(__file__).with_name("frontend") / "complex_construction.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, complex_source, "-o", "complex-construction")
            run(str(root / "complex-construction"))
        for code, diagnostic in (
            ("constexpr float _Complex x=__builtin_complex(0.0,0x1.ffffffp0);", "representable"),
            ("constexpr float _Complex x=__builtin_complex(0x1.ffffffp0,0.0);", "representable"),
            ("constexpr float _Complex x=16777217;", "representable"),
            ("void f(void) { (void)__builtin_complex(0.0f,0.0); }", "matching real"),
            ("void f(int n,double _Complex x, ...) { (void)x; }", "complex parameter ABI"),
            ("void f(void) { (void)(__builtin_complex(1.0,2.0)+1.0); }", "complex arithmetic"),
            ("extern volatile double runtime; _Bool b=(_Bool)__builtin_complex(0.0,runtime);",
             "not a floating constant"),
            ("int f(void) { struct S { int member; } x={1}; if(x)return 1;return 0; }",
             "controlling expression must have scalar type"),
            ("int f(void) { return __builtin_complex(1.0,2.0) < 1.0; }", "ordered comparison"),
            ("int f(int *p) { return __builtin_complex(1.0,2.0) == p; }", "arithmetic operands"),
        ):
            (root / "bad-complex.c").write_text(code)
            bad = sp.run([cc, "-std=c23", "-c", "bad-complex.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and diagnostic in bad.stderr, bad
        builtin_types = str(Path(__file__).with_name("frontend") / "gnu_type_constant_builtins.c")
        for dialect in ("gnu99", "c23"):
            run(cc, "-std=" + dialect, "-O0", "-c", builtin_types, "-o", "gnu-type-builtin.o")
        compound_sizeof = str(Path(__file__).with_name("frontend") / "compound_sizeof.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, compound_sizeof, "-o", "compound-sizeof")
            run(str(root / "compound-sizeof"))
        (root / "bad-sizeof-type.c").write_text("int a=sizeof(static int);")
        bad = sp.run([cc, "-std=c23", "-fsyntax-only", "bad-sizeof-type.c"],
                     cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode and "storage class not allowed in type name" in bad.stderr, bad
        for code, reason in (
                ("int f(int x){return sizeof(static int){x};}",
                 "expected integer constant expression"),
                ("int f(void){int x; return sizeof(static int*){&x};}",
                 "static initializer refers to automatic object"),
                ("extern int f(void); int x=sizeof(int[]){f()};",
                 "expected integer constant expression")):
            (root / "bad-static-sizeof.c").write_text(code)
            bad = sp.run([cc, "-std=c23", "-fsyntax-only", "bad-static-sizeof.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and reason in bad.stderr, bad
        recovery = Path(__file__).with_name("frontend") / "compound_literal_recovery_invalid.c"
        bad = sp.run([cc, "-std=c23", "-c", str(recovery), "-o", "invalid-compound.o"],
                     cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode and not (root / "invalid-compound.o").exists(), bad
        for line, reason in ((6, "not constant"), (7, "not constant"),
                             (8, "automatic object"), (9, "address of register"),
                             (10, "storage class specifier in")):
            assert any(f"{recovery.name}:{line}:" in msg and reason in msg
                       for msg in bad.stderr.splitlines()), bad
        encoded = str(Path(__file__).with_name("frontend") / "encoded_string_concat.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, encoded, "-o", "encoded-concat")
            run(str(root / "encoded-concat"))
        (root / "bad-encoded-concat.c").write_text(
            'void *a=L"x" "" u"y";\n'
            'void *b=U"x" u8"y";\n'
            'void *c=u"x" L"y" U"z";\n')
        bad = sp.run([cc, "-std=c23", "-fsyntax-only", "bad-encoded-concat.c"],
                     cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode and bad.stderr.count("non-standard concatenation") == 3, bad
        spelling = str(Path(__file__).with_name("frontend") / "string_code_units.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, spelling, "-o", "string-units")
            run(str(root / "string-units"))
        for standard, expected in (("c17", False), ("c23", True)):
            macros = run(cc, "-std="+standard, "-E", "-dM", "calc.c", stdout=sp.PIPE).stdout
            assert ("#define __CHAR8_TYPE__ unsigned char" in macros) == expected
        (root / "wrong-units.c").write_text(
            'unsigned short a[] = u8"wide";\n'
            'int b[] = { U"unsigned" };\n'
            'unsigned int c[] = L"signed";\n'
            '_Bool d[] = "byte";\n'
            'unsigned _BitInt(8) e[] = u8"not char";\n'
            'void f(void) { struct { unsigned short s[3]; } v = { .s = u8"ab" }; }\n')
        bad = sp.run([cc, "-std=c23", "-c", "wrong-units.c", "-o", "wrong-units.o"],
                     cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode and bad.stderr.count("from a string literal with type array") == 6, bad
        assert not (root / "wrong-units.o").exists()
        (root / "array-init-errors.c").write_text(
            'int unknown[] = {};\n'
            'void f(int n) {\n'
            '  int nested[][n] = {};\n'
            '  int bad[n] = { [0] = (int){1}, [1] = 2 };\n'
            '  (void)(int[n]){};\n'
            '  (void)(int[]){};\n'
            '}\n')
        for action in ("-fsyntax-only", "-c"):
            bad = sp.run([cc, "-std=c23", "-pedantic-errors", action,
                          "array-init-errors.c", "-o", "array-init-errors.o"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and bad.stderr.count("zero or negative size array") == 2, bad
            for message in ("variable-sized object may not be initialized",
                            "compound literal has variable size", "array of unknown size with empty initializer"):
                assert bad.stderr.count(message) == 1, bad
            assert not (root / "array-init-errors.o").exists()
        # The strict-mode diagnostics must not reject real VLA empty init, a
        # constant-length array of pointers to VLAs, or an inferred bound.
        (root / "array-init-valid.c").write_text(
            'int test(int n) { int v[n] = {}; int *a[] = {v};\n'
            ' int (*p[2])[n] = {&v}; return v[n-1] || a[0]!=v || p[0]!=&v || p[1]!=0; }\n'
            'int main(void) { return test(7); }\n')
        run(cc, "-std=c23", "-pedantic-errors", "-O2", "array-init-valid.c", "-o", "array-valid")
        run(str(root / "array-valid"))
        (root / "array-init-gnu.c").write_text('int a[] = {}; static_assert(sizeof(a)==0);\n')
        run(cc, "-std=gnu23", "-fsyntax-only", "array-init-gnu.c")
        for declared in (
            "void f(void) { &(register int){42}; }",
            "struct S { int a,b; }; void f(void) { &((register struct S){1,2}).b; }",
            "int *f(void) { return (register int[2]){1,2}; }",
            "int *f(void) { return &0[(register int[2]){1,2}]; }",
        ):
            (root / "bad-register-literal.c").write_text(declared)
            result = sp.run([cc, "-std=c2y", "-pedantic-errors", "-c", "bad-register-literal.c"],
                            cwd=root, env=env, text=True, capture_output=True)
            assert result.returncode and "address of register compound literal requested" in result.stderr, result.stderr
            assert not (root / "bad-register-literal.o").exists()
        (root / "register-literal.c").write_text(
            "struct P { int *p; }; int value = 17;\n"
            "int *referent(void) { return &*(register struct P){&value}.p; }\n"
            "int main(void) {\n"
            "   static_assert(sizeof ((register int[2]){1,2}) == 2 * sizeof(int));\n"
            "   return *referent() + (register int){4} + 1[(register int[2]){1,2}] != 23;\n"
            "}\n"
        )
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c2y", "-pedantic-errors", opt, "register-literal.c", "-o", "register-literal")
            run(str(root / "register-literal"))
        result = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only", "register-literal.c"],
                        cwd=root, env=env, text=True, capture_output=True)
        assert result.returncode and "subscripting 'register' array before C2Y" in result.stderr, result.stderr
        (root / "duplicate-storage.c").write_text(
            "typedef typedef int tint;\n"
            "static static int a;\n"
            "extern extern int b;\n"
            "static _Thread_local _Thread_local int c;\n"
            "void g(void) { register register int d; }\n"
            "static _Thread_local int good;\n"
            "static const const int e = 1;\n"
        )
        for dialect in ("c17", "c23"):
            duplicate = sp.run([cc, "-std=" + dialect, "-pedantic-errors", "-fsyntax-only", "duplicate-storage.c"],
                               cwd=root, env=env, text=True, capture_output=True)
            assert duplicate.returncode and duplicate.stderr.count("error: duplicate '") == 5, duplicate.stderr
            assert duplicate.stderr.count("error:") == 5, duplicate.stderr
        (root / "duplicate-compound.c").write_text(
            "int *a = &(static static int){0};\n"
            "void f(void) {\n"
            "    (void)(register register int){0};\n"
            "    (void)(static thread_local thread_local int){0};\n"
            "    (void)(static constexpr int){0};\n"
            "}\n"
        )
        duplicate = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only", "duplicate-compound.c"],
                           cwd=root, env=env, text=True, capture_output=True)
        assert duplicate.returncode and duplicate.stderr.count("error: duplicate '") == 3, duplicate.stderr
        assert duplicate.stderr.count("error:") == 3, duplicate.stderr
        active_tags = str(Path(__file__).with_name("frontend") / "active_record_tags.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, active_tags, "-o", "active-tags")
            run(str(root / "active-tags"))
        selection = str(Path(__file__).with_name("frontend") / "selection_declarations.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c2y", "-pedantic-errors", opt, selection, "-o", "selection-declarations")
            run(str(root / "selection-declarations"))
        for source, diagnostic in (
            ("void f(int n) {goto target; if (int a[n] = {}; a[0]) {target:;}}", "enters scope of a variably modified identifier"),
            ("void f(int n,int x){switch(x){if(int a[n]={};a[0]){case 0:;}}}", "case enters"),
            ("int f(void) {if (int x=1); return x;}", "undeclared expression identifier 'x'"),
            ("void f(void){if (int a=1,b=2);}", "only declare a single object"),
            ("void f(void){switch (int z);}", "must have an initializer"),
        ):
            (root / "bad-selection.c").write_text(source)
            result = sp.run([cc, "-std=c2y", "-pedantic-errors", "-c", "bad-selection.c"],
                            cwd=root, env=env, text=True, capture_output=True)
            assert result.returncode and diagnostic in result.stderr, result.stderr
            assert not (root / "bad-selection.o").exists()
        (root / "selection-compat.c").write_text("int main(void) {if (int i=1) return i-1; return 1;}\n")
        strict = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only", "selection-compat.c"],
                        cwd=root, env=env, text=True, capture_output=True)
        assert strict.returncode and "if declarations before C2Y" in strict.stderr, strict.stderr
        run(cc, "-std=c23", "-pedantic-errors", "-Wno-c23-c2y-compat", "selection-compat.c", "-o", "selection-compat")
        run(str(root / "selection-compat"))
        generic_c2y = str(Path(__file__).with_name("frontend") / "generic_type_c2y.c")
        for dialect in ("c23", "gnu23", "c2y"):
            for opt in ("-O0", "-O2"):
                pure_case("generic-c2y", "-std=" + dialect, opt, generic_c2y)
        strict = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only", generic_c2y],
                        cwd=root, env=env, capture_output=True, text=True)
        assert strict.returncode and "use of type name" in strict.stderr
        assert "association with incomplete type" in strict.stderr and "association with function type" in strict.stderr
        run(cc, "-std=c23", "-pedantic-errors", "-Wno-c23-c2y-compat", "-fsyntax-only", generic_c2y)
        compat = run(cc, "-std=c2y", "-pedantic-errors", "-Wc23-c2y-compat", "-fsyntax-only",
                     generic_c2y, stderr=sp.PIPE)
        assert "warning:" in compat.stderr and "[-Wc23-c2y-compat]" in compat.stderr
        (root / "generic-variable-length.c").write_text(
            "void f(int n) { (void)_Generic(n, int (*)[n]:1, default:0); }")
        bad = sp.run([cc, "-std=c2y", "-fsyntax-only", "generic-variable-length.c"],
                     cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode and "variable length type" in bad.stderr, bad
        (root / "unknown-attributes.c").write_text("""
[[unrecognized_plain]] extern int first;
[[gnu::unrecognized_scoped({(1), [2]})]] extern int second;
[[some_vendor::unrecognized_scoped]] extern int third;
[[gnu::const]] int pure_square(int x) { return x*x; }
int main(void) {
    [[gnu::unused]] int unused;
    [[gnu::const]] {}
    return pure_square(3)!=9;
}
""")
        plain = run(cc, "-std=c23", "unknown-attributes.c", "-o", "ignored-attribute", stderr=sp.PIPE)
        assert plain.stderr.count("warning:") == 4, plain.stderr
        run(str(root / "ignored-attribute"))
        strict = sp.run([cc, "-std=c23", "-pedantic-errors", "-c", "unknown-attributes.c",
                         "-o", "should-not-emit.o"], cwd=root, env=env, capture_output=True, text=True)
        assert strict.returncode and not (root / "should-not-emit.o").exists(), strict
        assert strict.stderr.count("error:") == 1 and strict.stderr.count("warning:") == 3, strict.stderr
        quiet = run(cc, "-std=c23", "-pedantic-errors", "-Wno-attributes", "-fsyntax-only",
                    "unknown-attributes.c", stderr=sp.PIPE)
        assert not quiet.stderr, quiet.stderr
        alt_padding = str(Path(__file__).with_name("frontend") / "asm_alt_padding.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu11", opt, alt_padding, "-o", "alt-padding")
            run(str(root / "alt-padding"))
        checked = str(Path(__file__).with_name("frontend") / "checked.c")
        run(cc, "-std=c23", checked, "-o", "checked")
        run(str(root / "checked"))
        (root / "operators.c").write_text("""
%:define JOIN(a,b) a %:%: b
static_assert(2 + 3 * 4 == 14 && 25 / 3 % 5 == 3);
static_assert(1 << 2 + 1 == 8 && 32 >> 2 - 1 == 16);
static_assert(2 < 3 == 1 && 3 > 2 && 2 <= 2 && 4 >= 3 && 1 != 0);
static_assert((1 | 2 ^ 3 & 4) == 3 && (0 || 1 && 1));
int main(void) <%
  unsigned v<:1:> = <% 3 %>;
  unsigned *p = v;
  *p += 2; *p *= 7; *p -= 3; *p /= 2; *p %= 9;
  if (*p != 7) return 1;
  *p JOIN(<,<=) 2; *p >>= 1; *p &= 11; *p ^= 3; *p |= 16;
  if ((*p)++ != 25 || --*p != 25) return 2;
  return v<:0:> != 25;
%>
""")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, "operators.c", "-o", "operators")
            run(str(root / "operators"))
        bit_intrinsics = str(Path(__file__).with_name("frontend") / "bit_intrinsics.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, bit_intrinsics, "-o", "bit-intrinsics")
            run(str(root / "bit-intrinsics"))
        ternary_cond = str(Path(__file__).with_name("frontend") / "ternary_cond.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, ternary_cond, "-o", "ternary-cond")
            run(str(root / "ternary-cond"))
        constexpr_quals = str(Path(__file__).with_name("frontend") / "constexpr_quals.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, constexpr_quals, "-o", "constexpr-quals")
            run(str(root / "constexpr-quals"))
        (root / "constexpr-pointer-store.c").write_text(
            "constexpr int *p = nullptr; void f(void) { p = nullptr; }")
        bad = sp.run([cc, "-std=c23", "-fsyntax-only", "constexpr-pointer-store.c"],
                     cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode and "modifiable lvalue" in bad.stderr, bad
        (root / "constexpr-pointer-literal.c").write_text(
            "void f(void) { int *const *p = &(constexpr int *){nullptr}; (void)p; }")
        run(cc, "-std=c23", "-fsyntax-only", "constexpr-pointer-literal.c")
        nullptr_contexts = Path(__file__).with_name("frontend") / "nullptr_constant_contexts.c"
        bad = sp.run([cc, "-std=gnu23", "-fsyntax-only", str(nullptr_contexts)],
                     cwd=root, env=env, capture_output=True, text=True)
        errors = [line for line in bad.stderr.splitlines() if " error: " in line]
        expected = ["not an integer constant", "not an integer constant",
                    "not an integer constant", "not of integer type", "not an integer",
                    "an integer constant", "an integer constant", "an integer constant",
                    "switch quantity not an integer"]
        assert bad.returncode and len(errors) == len(expected), bad.stderr
        assert all(want in got for want, got in zip(expected, errors)), bad.stderr
        nullptr_conversions = Path(__file__).with_name("frontend") / "nullptr_conversions.c"
        bad = sp.run([cc, "-std=c23", "-pedantic-errors", "-DINVALID", "-fsyntax-only",
                      str(nullptr_conversions)], cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode and bad.stderr.count(" error: ") == 11, bad.stderr
        assert "expected 'nullptr_t' but argument is of type 'int'" in bad.stderr, bad.stderr
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, str(nullptr_conversions), "-o", "nullptr-conversions")
            run(str(root / "nullptr-conversions"))
        literal_names = str(Path(__file__).with_name("frontend") / "dialect_literal_names.c")
        for dialect in ("c89", "c99", "c11", "c17", "gnu17", "c23", "gnu23", "c2y"):
            for opt in ("-O0", "-O2"):
                pure_case("dialect-literal-names", "-std=" + dialect, opt,
                          "-pedantic-errors", literal_names)
        for name in ("true", "false", "nullptr"):
            (root / "undeclared-literal.c").write_text(f"void use(void) {{ (void){name}; }}\n")
            legacy = sp.run([cc, "-std=c17", "-fsyntax-only", "undeclared-literal.c"],
                            cwd=root, env=env, text=True, capture_output=True)
            assert legacy.returncode and f"undeclared expression identifier '{name}'" in legacy.stderr, legacy
        snan = Path(__file__).with_name("frontend") / "signaling_nans.c"
        run(cc, "-std=c23", "-fsignaling-nans", "-fno-signaling-nans",
            "-fsyntax-only", str(snan))
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", "-fsignaling-nans", opt,
                "-DEXPECT_FLAG", str(snan), "-lm", "-o", "signaling-nans")
            run(str(root / "signaling-nans"))
        constexpr_chain = str(Path(__file__).with_name("frontend") / "constexpr_chain.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, constexpr_chain, "-o", "constexpr-chain")
            run(str(root / "constexpr-chain"))
        (root / "constexpr-chain-ice.c").write_text("constexpr int x=(int)(double)3.0;")
        broken = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only",
                         "constexpr-chain-ice.c"], cwd=root, env=env, capture_output=True, text=True)
        assert broken.returncode and "not an integer constant expression" in broken.stderr, broken
        (root / "constexpr-compound-chain.c").write_text(
            "int f(void){constexpr auto a=(constexpr int){(constexpr int){5}};"
            "static_assert(a==5);return a;}")
        run(cc, "-std=c23", "-pedantic-errors", "-fsyntax-only", "constexpr-compound-chain.c")
        int_float_round = str(Path(__file__).with_name("frontend") / "int_float_round.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, int_float_round, "-o", "int-float-round")
            run(str(root / "int-float-round"))
        double_arithmetic_round = str(Path(__file__).with_name("frontend") / "double_arithmetic_round.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, double_arithmetic_round, "-o", "double-arithmetic-round")
            run(str(root / "double-arithmetic-round"))
        constexpr_bad_storage = str(Path(__file__).with_name("frontend") / "constexpr_storage_invalid.c")
        bad = sp.run([cc, "-std=c23", "-pedantic-errors", "-c", constexpr_bad_storage,
                      "-o", "invalid-constexpr-storage.o"],
                     cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode and not (root / "invalid-constexpr-storage.o").exists(), bad
        for line in (2, 3, 4, 5, 6, 7, 8, 9, 10, 13, 15):
            assert f"constexpr_storage_invalid.c:{line}:" in bad.stderr, bad.stderr
        for line in (14, 16):
            assert f"constexpr_storage_invalid.c:{line}:" not in bad.stderr, bad.stderr
        constexpr_bad_objects = str(Path(__file__).with_name("frontend") / "constexpr_object_invalid.c")
        bad = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only", constexpr_bad_objects],
                     cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode, bad
        for line in (11, 12, 13, 14, 15, 16, 17, 19, 22, 23, 24, 25):
            assert f"constexpr_object_invalid.c:{line}:" in bad.stderr, bad.stderr
        for line in (8, 9, 10, 18, 26):
            assert f"constexpr_object_invalid.c:{line}:" not in bad.stderr, bad.stderr
        constexpr_bad_init = str(Path(__file__).with_name("frontend") / "constexpr_initializer_invalid.c")
        bad = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only", constexpr_bad_init],
                     cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode, bad
        for line in range(3, 9):
            assert f"constexpr_initializer_invalid.c:{line}:" in bad.stderr, bad.stderr
        for line in range(9, 14):
            assert f"constexpr_initializer_invalid.c:{line}:" not in bad.stderr, bad.stderr
        constexpr_exact = str(Path(__file__).with_name("frontend") / "constexpr_exact.c")
        run(cc, "-std=c23", constexpr_exact, "-o", "constexpr-exact")
        run(str(root / "constexpr-exact"))
        for bad in range(1, 8):
            rejected = sp.run([cc, "-std=c23", f"-DBAD={bad}", "-fsyntax-only",
                               constexpr_exact], cwd=root, env=env,
                              capture_output=True, text=True)
            reason = "is not an integer constant expression" if bad == 5 else "initializer not representable in type of object"
            assert rejected.returncode and reason in rejected.stderr, rejected
        bitfield_init = str(Path(__file__).with_name("frontend") / "unnamed_bitfield_init.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu11", opt, bitfield_init, "-o", "bitfield-init")
            run(str(root / "bitfield-init"))
        (root / "prototype-abi.c").write_text(
            "long f(long (__attribute__((ms_abi)) *handler)(unsigned long, void *));")
        run(cc, "-std=gnu11", "-Werror=strict-prototypes", "-fsyntax-only", "prototype-abi.c")
        (root / "prototype.c").write_text(
            "int f(void); int f(){return 1;} int k(a)int a;{return a;} int cb(int (*)());")
        proto = run(cc, "-std=c17", "-Wstrict-prototypes", "-Wold-style-definition",
                    "-fsyntax-only", "prototype.c", stderr=sp.PIPE)
        assert proto.stderr.count("[-Wstrict-prototypes]") == 2, proto.stderr
        assert proto.stderr.count("[-Wold-style-definition]") == 2, proto.stderr
        run(cc, "-std=c17", "-Werror", "-Wstrict-prototypes", "-Wno-strict-prototypes",
            "-Wold-style-definition", "-Wno-old-style-definition", "-fsyntax-only", "prototype.c")
        run(cc, "-std=c17", "-Werror", "-Wstrict-prototypes", "-Wno-error=strict-prototypes",
            "-Wold-style-definition", "-Wno-error=old-style-definition",
            "-fsyntax-only", "prototype.c", stderr=sp.PIPE)
        (root / "implicit-call.c").write_text(
            "int main(void) { unsigned char c = 9; float x = 1.5f; "
            "return check_call(c, x) != 0; }\n"
            "int check_call(int, double);\n")
        (root / "implicit-provider.c").write_text(
            "int check_call(int c, double x) { return c != 9 || x != 1.5; }\n")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu89", opt, "implicit-call.c", "implicit-provider.c",
                "-o", "implicit-call")
            run(str(root / "implicit-call"))
        run(cc, "-std=gnu89", "-Wextra", "-Werror", "-fsyntax-only", "implicit-call.c")
        run(cc, "-std=gnu89", "-Wall", "-Werror", "-Wno-implicit-function-declaration",
            "-fsyntax-only", "implicit-call.c")
        wall = sp.run([cc, "-std=gnu89", "-Wall", "-Werror", "-fsyntax-only", "implicit-call.c"],
                      cwd=root, env=env, capture_output=True, text=True)
        assert wall.returncode and "[-Wimplicit-function-declaration]" in wall.stderr, wall
        for flag, msg in (("-std=gnu99", "undeclared expression identifier"),
                          ("-std=c23", "undeclared expression identifier"),
                          ("-Werror=implicit-function-declaration",
                           "implicit declaration of function 'check_call'")):
            bad = sp.run([cc, "-std=gnu89", flag, "-fsyntax-only", "implicit-call.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and msg in bad.stderr, bad
        for source, msg in (
            ("int f(void) { return gone(1); } double gone(int);",
             "conflicting declaration"),
            ("int f(void) { return gone; }", "undeclared expression identifier"),
            ("int f(void) { return &gone != 0; }", "undeclared expression identifier"),
            ("int gone; int f(void) { return gone(1); }", "called expression"),
        ):
            (root / "bad-implicit-call.c").write_text(source)
            bad = sp.run([cc, "-std=gnu89", "-fsyntax-only", "bad-implicit-call.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and msg in bad.stderr, bad
        implicit = str(Path(__file__).with_name("frontend") / "c90_implicit_definition.c")
        for dialect in ("c89", "gnu89"):
            for opt in ("-O0", "-O2"):
                run(cc, "-std="+dialect, "-pedantic-errors", opt, implicit, "-o", "legacy")
                run(str(root / "legacy"))
        for dialect in ("gnu99", "c17", "c23", "gnu23"):
            bad = sp.run([cc, "-std="+dialect, "-fsyntax-only", implicit],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and "expected a type specifier" in bad.stderr, bad
        for flag, msg in (("-Werror=implicit-int", "return type defaults"),
                          ("-Werror=missing-parameter-type", "defaults to 'int'")):
            bad = sp.run([cc, "-std=gnu89", flag, "-fsyntax-only", implicit],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and msg in bad.stderr, bad
        (root / "c23-legacy-def.c").write_text("""
int f(double, int, int);
int f(x,y,z) signed char z; float x; short y; {
  return x == 3.5f ? y+z : -100;
}
int legacy(x,y) float x; unsigned char y; {
  return x == 1.5f ? y : -100;
}
int g(){return 1;}
int main(void){
  return f(3.5f,(short)100,(signed char)-7)!=93 ||
         legacy(1.5f,(unsigned char)250)!=250 || g()!=1;
}
""")
        for dialect in ("c23", "gnu23"):
            for flags, kind in [
                ((), "warning"),
                (("-pedantic-errors",), "error"),
                (("-Werror",), "error"),
                (("-Werror=old-style-definition",), "error"),
                (("-pedantic-errors", "-Wno-old-style-definition"), None),
                (("-Werror=old-style-definition", "-Wno-old-style-definition"), None),
                (("-Wno-old-style-definition", "-Werror=old-style-definition"), "error"),
                (("-pedantic-errors", "-Wno-error=old-style-definition"), "warning"),
                (("-Werror", "-Wno-error=old-style-definition"), "warning"),
            ]:
                result = sp.run([cc, f"-std={dialect}", *flags, "-fsyntax-only",
                                 "c23-legacy-def.c"], cwd=root, env=env,
                                capture_output=True, text=True)
                assert bool(result.returncode)==(kind=="error"), (flags, result)
                if kind:
                    assert kind+": old-style function definition" in result.stderr, result
                    if kind=="warning":
                        assert result.stderr.count("old-style function definition")==2, result
                else:
                    assert not result.stderr, result
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, "-Wno-old-style-definition",
                "c23-legacy-def.c", "-o", "c23-legacy-def")
            run(str(root / "c23-legacy-def"))
        for bad in (
            "int f(a);",
            "typedef int F(a);",
            "int (*f)(a);",
            "int f(true) int true; {return 1;}",
            "int f(a){return a;}",
            "int f(); int f(a) int a; {return a;}",
        ):
            (root / "c23-legacy-bad.c").write_text(bad)
            result = sp.run([cc, "-std=c23", "-Wno-old-style-definition",
                             "-fsyntax-only", "c23-legacy-bad.c"], cwd=root, env=env,
                            capture_output=True, text=True)
            assert result.returncode, (bad, result)
        (root / "incompatible.c").write_text(
            "int a(...);int a();int b(int);int b(...);int ok(void);")
        mismatch = sp.run([cc, "-std=c23", "-c", "incompatible.c"], cwd=root, env=env,
                          capture_output=True, text=True)
        assert mismatch.returncode and not (root / "incompatible.o").exists(), mismatch
        assert mismatch.stderr.count("conflicting types") == 2, mismatch.stderr
        assert mismatch.stderr.count("previous declaration") == 2, mismatch.stderr
        enum_ranges = str(Path(__file__).with_name("frontend") / "enum_ranges.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, enum_ranges, "-o", "enum-ranges")
            run(str(root / "enum-ranges"))
        bad_ellipsis = str(Path(__file__).with_name("frontend") / "gnu_attributed_ellipsis_error.c")
        rc = sp.run([cc, "-std=gnu23", "-fsyntax-only", bad_ellipsis], cwd=root,
                    env=env, text=True, capture_output=True)
        assert rc.returncode == 1, rc.stderr
        for line in (1, 2, 3, 4):
            assert any(f":{line}:" in msg and "expected a parameter declaration" in msg
                       for msg in rc.stderr.splitlines()), rc.stderr
        assert rc.stderr.count(": error: ") == 5, rc.stderr
        assert "array bound is negative" in rc.stderr, rc.stderr
        good_ellipsis = str(Path(__file__).with_name("frontend") / "gnu_ellipsis_attributes.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", "-pedantic-errors", opt, good_ellipsis, "-o", "gnu-ellipsis")
            run(str(root / "gnu-ellipsis"))
        va_tail = str(Path(__file__).with_name("frontend") / "c23_va_start_tail.c")
        for opt in ("-O0", "-O2"):
            diag = run(cc, "-std=c23", opt, va_tail, "-o", "va-tail", stderr=sp.PIPE)
            assert diag.stderr.count("[-Wvarargs]") == 3, diag.stderr
            for message in ("not last named argument", "additional arguments", "'register' storage"):
                assert message in diag.stderr, diag.stderr
            run(str(root / "va-tail"))
        run(cc, "-std=c23", "-Werror", "-Wno-varargs", "-fsyntax-only", va_tail)
        va_list_compat = str(Path(__file__).with_name("frontend") / "va_list_compat.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu11", opt, va_list_compat, "-o", "va-list-compat")
            run(str(root / "va-list-compat"))
        va_payload = str(Path(__file__).with_name("frontend") / "cir_va_arg_payload.c")
        cir_payload = run(fe, "--emit-cir", "-std=gnu23", va_payload, stdout=sp.PIPE).stdout
        for expected in ("ptr64 of i32", "ptr64 of f80", "ptr64 of f64",
                         "ptr64 of aggregate[16,8]", "ptr64 of u128"):
            assert f"va_arg {expected}" in cir_payload, cir_payload
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, va_payload, "-o", "cir-va-arg-payload")
            run(str(root / "cir-va-arg-payload"))
        auto_underspecified = str(Path(__file__).with_name("frontend") / "auto_underspecified.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, auto_underspecified, "-o", "auto-underspecified")
            run(str(root / "auto-underspecified"))
        (root / "gnu-auto.c").write_text(
            "int x; int f(void){ __auto_type x=sizeof(x); return x; }")
        run(cc, "-std=gnu23", "-fsyntax-only", "gnu-auto.c")
        for code, reason in (
                ("int x; void f(void){ auto x=sizeof(x); }", "referenced in its initializer"),
                ("int x; auto x=5;", "already declared in this scope"),
                ("void f(void){ auto x=(struct T*)0; }", "declared in underspecified"),
                ("void f(void){ auto x=(struct T{int a;}){1}; }", "defined in underspecified")):
            (root / "bad-auto.c").write_text(code)
            bad = sp.run([cc, "-std=c23", "-fsyntax-only", "bad-auto.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and reason in bad.stderr, bad
        (root / "auto-recovery.c").write_text("""
auto;
auto *p = (int *)0;
auto missing;
auto malformed {}
auto a = (1 + 2), skipped = 7;
extern int x;
auto x = 1;
void f(auto arg) {}
auto self = sizeof(self);
void g(void) { static int auto bad = 1; static auto brace = {0}; }
static_assert(0, "continues after bad auto declarations");
""")
        auto_bad = sp.run([cc, "-std=c23", "-c", "auto-recovery.c", "-o", "auto-bad.o"],
                          cwd=root, env=env, capture_output=True, text=True)
        assert auto_bad.returncode and not (root/"auto-bad.o").exists(), auto_bad
        for reason in ("empty declaration", "plain identifier", "initialized data declaration",
                       "single declarator", "already declared in this scope",
                       "storage class specified for parameter", "referenced in its initializer",
                       "multiple storage classes", "expected expression",
                       "continues after bad auto declarations"):
            assert reason in auto_bad.stderr, (reason, auto_bad)
        (root / "auto-valid-storage.c").write_text(
            "int main(void){ static auto b=1; auto int c=2; return b+c!=3; }")
        run(cc, "-std=c23", "-pedantic-errors", "auto-valid-storage.c", "-o", "auto-valid")
        run(str(root / "auto-valid"))
        control_scope = str(Path(__file__).with_name("frontend") / "control_scope.c")
        for std in ("c99", "gnu11", "c23"):
            pure_case("control-scope", f"-std={std}", control_scope)
        legacy = sp.run([cc, "-std=c89", "-fsyntax-only", control_scope],
                        cwd=root, env=env, capture_output=True, text=True)
        assert legacy.returncode and "redeclaration of 'left'" in legacy.stderr, legacy
        for name in ("conditional_omit", "conditional_static"):
            fixture = str(Path(__file__).with_name("frontend") / (name + ".c"))
            for opt in ("-O0", "-O2"):
                run(cc, "-std=gnu23", opt, fixture, "-o", name)
                run(str(root / name))
            strict = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only", fixture],
                            cwd=root, env=env, capture_output=True, text=True)
            assert strict.returncode and "empty true operand requires GNU" in strict.stderr, strict
        for name in ("flexible_static", "flexible_static_gcc"):
            fixture = str(Path(__file__).with_name("frontend") / (name + ".c"))
            for opt in ("-O0", "-O2"):
                run(cc, "-std=gnu23", opt, fixture, "-o", name)
                run(str(root / name))
        # GCC accepts the static extension in ISO dialects unless pedantic
        # errors are requested (CPython uses -std=c11 for its empty keys).
        flex_gcc = str(Path(__file__).with_name("frontend") / "flexible_static_gcc.c")
        for standard in ("c11", "c17", "c23"):
            for opt in ("-O0", "-O2"):
                run(cc, "-std=" + standard, opt, flex_gcc, "-o", "flexible-iso")
                run(str(root / "flexible-iso"))
            strict = sp.run([cc, "-std=" + standard, "-pedantic-errors",
                             "-fsyntax-only", flex_gcc],
                            cwd=root, env=env, capture_output=True, text=True)
            assert strict.returncode and "initialization of a flexible array member is a GNU extension" in strict.stderr, strict
        fixture = str(Path(__file__).with_name("frontend") / "flexible_static.c")
        run(cc, "-std=gnu23", "-c", fixture, "-o", "flexible.o")
        symbols = run("readelf", "--wide", "--syms", "flexible.o", stdout=sp.PIPE)
        sizes = {f[-1]: int(f[2]) for line in symbols.stdout.splitlines()
                 if len(f := line.split()) == 8 and f[3] == "OBJECT"}
        for sym, size in {"one": 8, "several": 20, "nominal": 4,
                          "short_text": 18, "long_text": 34, "relocs": 24}.items():
            assert sizes.get(sym) == size, (sym, sizes)
        for standard, decl in (
            ("c11", "void f(void) { struct S x = { .tail = {1} }; }"),
            ("c11", "struct W { struct S s; }; struct W x = { .s.tail = {1} };"),
            ("gnu23", "void f(void) { struct S x = { .tail = {1} }; }"),
            ("gnu23", "struct W { struct S s; }; struct W x = { .s.tail = {1} };"),
        ):
            (root / "bad-flex.c").write_text("struct S { int head; int tail[]; }; " + decl)
            bad = sp.run([cc, "-std=" + standard, "-fsyntax-only", "bad-flex.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and "flexible array member initializer" in bad.stderr, bad
        prototype_vla = str(Path(__file__).with_name("frontend") / "prototype_vla.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c17", "-pedantic-errors", opt, prototype_vla, "-o", "prototype-vla")
            run(str(root / "prototype-vla"))
        (root / "prototype-countof.c").write_text(
            "void f(int (*v)[*][5], int (*q)[_Countof(*v)]);\n"
            "void g(int (*v)[3][*][5], int (*q)[_Countof(*v)]);\n")
        run(cc, "-std=c2y", "-pedantic-errors", "-fsyntax-only", "prototype-countof.c")
        for source, reason in (
            ("int outside[*];", "only allowed in function prototype scope"),
            ("void f(int a[*]) {}", "only allowed in function prototype scope"),
            ("void f(int (*a)[*][5]) {}", "only allowed in function prototype scope"),
            ("void f(int a[static *]);", "unspecified variable length array bound"),
            ("void f(int (*a)[5][]);", "complete object type"),
            ("void f(int (*a)[*][2]); void f(int (*a)[3][4]);", "conflicting types"),
        ):
            (root / "bad-prototype-vla.c").write_text(source)
            wrong_bound = sp.run([cc, "-std=c17", "-pedantic-errors", "-fsyntax-only",
                                  "bad-prototype-vla.c"], cwd=root, env=env, text=True, capture_output=True)
            assert wrong_bound.returncode == 1 and reason in wrong_bound.stderr, (source, wrong_bound.stderr)
        (root / "plain-void-formal.c").write_text("""
typedef void Void;
int no_parameters(Void);
int no_parameters(void) { return 12; }
int pointer_parameter(register void *p) { return p == 0; }
int main(void) {
    return no_parameters() != 12 || !pointer_parameter(0);
}
""")
        run(cc, "-std=c17", "-pedantic-errors", "plain-void-formal.c", "-o", "plain-void-formal")
        run(str(root / "plain-void-formal"))
        (root / "invalid-void-formal.c").write_text("""
void before(const void);
void after(void volatile);
typedef const void QualifiedVoid;
void through_typedef(QualifiedVoid);
void stored(register void);
void varargs(void, ...);
void named(void not_an_object);
static_assert(0, "continues after bad void formals");
""")
        void_formal = sp.run([cc, "-std=c23", "-fsyntax-only", "invalid-void-formal.c"],
                             cwd=root, env=env, text=True, capture_output=True)
        assert void_formal.returncode == 1, void_formal.stderr
        assert void_formal.stderr.count("'void' as parameter must not have type qualifiers") == 3, void_formal.stderr
        for reason in ("invalid storage class", "first and only parameter", "argument may not have 'void' type",
                       "continues after bad void formals"):
            assert reason in void_formal.stderr, (reason, void_formal.stderr)
        (root / "incomplete-location.c").write_text("""
struct Forward;
static int before(struct Forward *p, int (*array)[]) {
    typeof(*p) *q = &*p;
    (void)*array;
    return _Generic(*q, default: q == p);
}
struct Forward { int member; };
int main(void) {
    struct Forward obj = { 7 };
    struct Forward *p = &obj;
    int a[2] = { 0 };
    (void)*p;
    return !before(p, &a) || p->member != 7;
}
""")
        run(cc, "-std=c23", "-pedantic-errors", "incomplete-location.c", "-o", "incomplete-location")
        run(str(root / "incomplete-location"))
        (root / "incomplete-value.c").write_text("""
struct Forward;
void f(struct Forward *p) {
    (void)*p;
    *p;
    (void)(*p, 1);
    (void)(1, *p);
    for (*p; 0; *p) {}
}
struct Forward { int member; };
""")
        incomplete_value = sp.run([cc, "-std=c2y", "-fsyntax-only", "incomplete-value.c"],
                                  cwd=root, env=env, text=True, capture_output=True)
        assert incomplete_value.returncode == 1, incomplete_value.stderr
        assert incomplete_value.stderr.count("incomplete type 'struct Forward' where a complete type is required") == 6, incomplete_value.stderr
        source_location = str(Path(__file__).with_name("frontend") / "source_location.c")
        run(cc, "-std=c17", "-pedantic-errors", "-DEXPECT_ALL",
            "-fmacro-prefix-map=/virtual/test/input-source.c=final/full.c",
            "-fmacro-prefix-map=input-source.c=final-base.c", source_location, "-o", "source-location")
        run(str(root / "source-location"))
        (root / "source-location-args.c").write_text("int bad = __builtin_LINE(1);\n")
        invalid_source_loc = sp.run([cc, "-std=c17", "-fsyntax-only", "source-location-args.c"],
                                   cwd=root, env=env, text=True, capture_output=True)
        assert invalid_source_loc.returncode == 1 and "expected ')'" in invalid_source_loc.stderr, invalid_source_loc.stderr
        sizeof_vla_eval = str(Path(__file__).with_name("frontend") / "sizeof_vla_eval.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c17", "-pedantic-errors", opt, sizeof_vla_eval, "-o", "sizeof-vla-eval")
            run(str(root / "sizeof-vla-eval"))
        vm_compound_literal = str(Path(__file__).with_name("frontend") / "vm_compound_literal.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c17", "-pedantic-errors", opt, vm_compound_literal, "-o", "vm-compound-literal")
            run(str(root / "vm-compound-literal"))
        (root / "prefix-compound.c").write_text("""
int main(void) {
    int a = ++(int){41}, b = --(int[]){8, 10}[1];
    int v = 5, c = ++(v);
    return a != 42 || b != 9 || c != 6 || v != 6;
}
""")
        run(cc, "-std=c99", "-pedantic-errors", "prefix-compound.c", "-o", "prefix-compound")
        run(str(root / "prefix-compound"))
        (root / "prefix-cast.c").write_text("int bad(int x) { return ++(__typeof__(x))x; }\n")
        prefix_cast = sp.run([cc, "-std=c99", "-pedantic-errors", "-fsyntax-only", "prefix-cast.c"],
                             cwd=root, env=env, text=True, capture_output=True)
        assert prefix_cast.returncode == 1 and "requires a modifiable lvalue" in prefix_cast.stderr, prefix_cast.stderr
        same_type_cast = str(Path(__file__).with_name("frontend") / "explicit_same_type_cast.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, same_type_cast, "-o", "same-type-cast")
            run(str(root / "same-type-cast"))
        (root / "cast-lvalue.c").write_text("typedef int T; void f(T x) { (T)x = 1; }\n")
        cast_lvalue = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only", "cast-lvalue.c"],
                             cwd=root, env=env, text=True, capture_output=True)
        assert cast_lvalue.returncode == 1 and "modifiable lvalue" in cast_lvalue.stderr, cast_lvalue.stderr
        inferred_vla_pointer = str(Path(__file__).with_name("frontend") / "inferred_vla_pointer.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, inferred_vla_pointer, "-o", "inferred-vla-pointer")
            run(str(root / "inferred-vla-pointer"))
        anonymous_fixed_enum = str(Path(__file__).with_name("frontend") / "anonymous_fixed_enum.c")
        run(cc, "-std=c23", "-pedantic-errors", anonymous_fixed_enum, "-o", "anonymous-fixed-enum")
        run(str(root / "anonymous-fixed-enum"))
        free_labels = str(Path(__file__).with_name("frontend") / "free_labels.c")
        for flags, result, severity in (
            (["-std=c23", "-pedantic-errors"], 0, None),
            (["-std=c23", "-pedantic-errors", "-Wc11-c23-compat"], 0, "warning"),
            (["-std=c11", "-Wc11-c23-compat"], 0, "warning"),
            (["-std=c11", "-pedantic"], 0, "warning"),
            (["-std=c11", "-pedantic-errors"], 1, "error"),
            (["-std=c11", "-pedantic-errors", "-Wno-c11-c23-compat"], 0, None),
            (["-std=c11", "-pedantic-errors", "-Wno-free-labels"], 0, None),
            (["-std=c11", "-pedantic-errors", "-Wno-error=free-labels"], 0, "warning"),
            (["-std=c23", "-Wfree-labels", "-Werror", "-Wno-error=free-labels"], 0, "warning"),
            (["-std=c23", "-Werror=free-labels"], 1, "error"),
            (["-std=c23", "-Wc11-c23-compat", "-Werror", "-w"], 0, None),
        ):
            rc = sp.run([cc, *flags, "-fsyntax-only", free_labels], cwd=root,
                        env=env, text=True, capture_output=True)
            assert rc.returncode == result, (flags, rc.stderr)
            if severity:
                assert rc.stderr.count(f": {severity}: ") == 4, (flags, rc.stderr)
                assert rc.stderr.count("[-Wfree-labels]") == 4, (flags, rc.stderr)
                assert rc.stderr.count("a declaration is not a statement") == 2, rc.stderr
                assert rc.stderr.count("label at end of compound statement") == 2, rc.stderr
            else:
                assert not rc.stderr, (flags, rc.stderr)
        run(cc, "-std=c23", "-pedantic-errors", free_labels, "-o", "free-labels")
        run(str(root / "free-labels"))
        (root / "free-label-attribute.c").write_text(
            "typedef int T; int f(void) { outer: [[maybe_unused]] T: "
            "[[maybe_unused]] int x=4; return x; }\n")
        attributed_label = run(cc, "-std=c23", "-Wfree-labels", "-fsyntax-only",
                               "free-label-attribute.c", stderr=sp.PIPE)
        assert attributed_label.stderr.count("[-Wfree-labels]") == 1, attributed_label.stderr
        assert "a declaration is not a statement" in attributed_label.stderr, attributed_label.stderr
        for_init = str(Path(__file__).with_name("frontend") / "for_init_dialects.c")
        for flags, result, severity in (
            (["-std=c23", "-pedantic-errors"], 0, None),
            (["-std=c23", "-pedantic-errors", "-Wc11-c23-compat"], 0, "warning"),
            (["-std=c23", "-Wc11-c23-compat", "-Werror"], 1, "error"),
            (["-std=c23", "-Wc11-c23-compat", "-Werror", "-w"], 0, None),
            (["-std=c11", "-Wc11-c23-compat"], 0, "warning"),
            (["-std=c99", "-pedantic"], 0, "warning"),
            (["-std=c99", "-pedantic-errors"], 1, "error"),
            (["-std=c99", "-pedantic-errors", "-Wno-c11-c23-compat"], 0, None),
            (["-std=c99"], 0, None),
        ):
            rc = sp.run([cc, *flags, "-fsyntax-only", for_init], cwd=root,
                        env=env, text=True, capture_output=True)
            assert rc.returncode == result, (flags, rc.stderr)
            if severity:
                assert rc.stderr.count(f": {severity}: ") == 9, (flags, rc.stderr)
                assert rc.stderr.count("in 'for' loop initial declaration") == 9, rc.stderr
                assert rc.stderr.count("declaration of non-variable") == 4, rc.stderr
                for diagnostic in ("static variable 'i'", "'extern' variable 'shared'",
                                   "'enum Introduced'", "'struct IntroducedRecord'",
                                   "'union IntroducedUnion'"):
                    assert diagnostic in rc.stderr, rc.stderr
            else:
                assert not rc.stderr, (flags, rc.stderr)
        rc = sp.run([cc, "-std=c99", "-pedantic-errors", "-c", for_init, "-o", "invalid-for-init.o"],
                    cwd=root, env=env, text=True, capture_output=True)
        assert rc.returncode == 1 and not (root / "invalid-for-init.o").exists(), rc.stderr
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, for_init, "-o", "for-init")
            run(str(root / "for-init"))
            run(cc, "-std=c99", "-pedantic-errors", "-DONLY_VALID_FOR_INIT", opt, for_init,
                "-o", "for-init")
            run(str(root / "for-init"))
        label_attributes = str(Path(__file__).with_name("frontend") / "label_attributes.c")
        run(cc, "-std=c23", "-Wunused-label", "-Werror", label_attributes, "-o", "label-attributes")
        run(str(root / "label-attributes"))
        (root / "label-attribute-declaration.c").write_text(
            "int f(void) { mark: __attribute__((unused)) int x = 1; return x; }\n")
        label_decl = run(cc, "-std=c23", "-Wunused-label", "-fsyntax-only",
                         "label-attribute-declaration.c", stderr=sp.PIPE)
        assert "appertains to the label" in label_decl.stderr, label_decl.stderr
        assert "unused label" not in label_decl.stderr, label_decl.stderr
        nested_direct = str(Path(__file__).with_name("frontend") / "gnu_nested_direct.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, nested_direct, "-o", "nested-direct")
            run(str(root / "nested-direct"))
            program_headers = run("readelf", "-W", "-l", "nested-direct", stdout=sp.PIPE).stdout
            stack_mode = next(line.split()[-2] for line in program_headers.splitlines() if "GNU_STACK" in line)
            assert stack_mode == "RW", program_headers
            exported = run("nm", "-g", "nested-direct", stdout=sp.PIPE).stdout
            assert ".c23.nested." not in exported, exported
        nested_vm = str(Path(__file__).with_name("frontend") / "gnu_nested_vm_result.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, nested_vm, "-o", "nested-vm-result")
            run(str(root / "nested-vm-result"))
        for source, reason in (
            ("int f(void) { int inner(void) { return 1; } asm volatile(\"\" : : \"r\"(inner)); return 0; }",
             "can only be called directly"),
            ("int f(int n) { int (*a(void))[n] { return 0; } typeof((n++, a)) x = a; return n; }",
             "can only be called directly"),
            ("int f(int n) { int (*a(void))[n] { return 0; } typeof((n++, a) == 0) x; return n; }",
             "may supply a type but not a function value"),
            ("int f(int n) { int (*a(void))[n] { return 0; } "
             "int sibling(void) { return sizeof *a(); } return sibling(); }",
             "variably modified nested function result requires its declaring function"),
            ("int (*f(void))(void) { int inner(void) { return 1; } return inner; }",
             "can only be called directly"),
            ("int f(void) { int inner(void) { return 1; } int (*p)(void) = &inner; return p(); }",
             "can only be called directly"),
            ("extern int call(int(*)(void)); int f(void) { int inner(void) { return 1; } return call(inner); }",
             "can only be called directly"),
            ("int f(int n) { int v[n]; int inner(void) { return v[0]; } return inner(); }",
             "variably modified or fixed-register nested function capture"),
            ("void f(void) { while(1){ void inner(void){break;} inner(); } }",
             "outside its enclosing construct"),
            ("void f(void) { __label__ lab; void inner(void) { goto lab; } lab: inner(); }",
             "undefined label"),
        ):
            (root / "nested-unsupported.c").write_text(source)
            nested_bad = sp.run([cc, "-std=gnu23", "-fsyntax-only", "nested-unsupported.c"],
                                cwd=root, env=env, text=True, capture_output=True)
            assert nested_bad.returncode == 1 and reason in nested_bad.stderr, (source, nested_bad.stderr)
        array_countof = str(Path(__file__).with_name("frontend") / "array_countof.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c2y", "-pedantic-errors", opt, array_countof, "-o", "array-countof")
            run(str(root / "array-countof"))
        (root / "bad-countof.c").write_text(
            "extern int unsized[]; int *pointer;\n"
            "int a = _Countof(unsized); int b = _Countof(pointer);\n")
        countof_errors = sp.run([cc, "-std=c2y", "-pedantic-errors", "-fsyntax-only", "bad-countof.c"],
                                cwd=root, env=env, text=True, capture_output=True)
        assert countof_errors.returncode == 1, countof_errors.stderr
        assert "incomplete type" in countof_errors.stderr and "argument of array type" in countof_errors.stderr
        generic_string = str(Path(__file__).with_name("frontend") / "generic_string_initializer.c")
        run(cc, "-std=c2y", "-pedantic-errors", generic_string, "-o", "generic-string")
        run(str(root / "generic-string"))
        for source in (
            'char other[] = "abc"; char invalid[] = _Generic(0, default: other);',
            'char invalid[4] = { _Generic(0, default: "abc"), 1 };',
            'char invalid[4] = { [0] = _Generic(0, default: "abc") };',
            'int invalid[] = _Generic(0, default: "abc");',
        ):
            (root / "invalid-generic-string.c").write_text(source)
            wrong_string = sp.run([cc, "-std=c2y", "-pedantic-errors", "-fsyntax-only",
                                   "invalid-generic-string.c"], cwd=root, env=env, text=True, capture_output=True)
            assert wrong_string.returncode == 1, (source, wrong_string.stderr)
        bitfield_result = str(Path(__file__).with_name("frontend") / "bitfield_result_promotion.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c17", "-pedantic-errors", opt, bitfield_result, "-o", "bitfield-result")
            run(str(root / "bitfield-result"))
        packed_result = str(Path(__file__).with_name("frontend") / "packed_bitfield_assignment.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu2x", opt, packed_result, "-o", "packed-assignment")
            run(str(root / "packed-assignment"))
        unnamed_consumer = str(Path(__file__).with_name("frontend") / "unnamed_bitfield_consumer.c")
        unnamed_producer = str(Path(__file__).with_name("frontend") / "unnamed_bitfield_producer.c")
        for consumer, producer in ((cc, "gcc"), ("gcc", cc)):
            run(consumer, "-std=c17", "-pedantic-errors", "-O2", "-c",
                unnamed_consumer, "-o", "unnamed-consumer.o")
            run(producer, "-std=c17", "-pedantic-errors", "-O2", "-c",
                unnamed_producer, "-o", "unnamed-producer.o")
            run("gcc", "unnamed-consumer.o", "unnamed-producer.o", "-o", "unnamed-abi")
            run(str(root / "unnamed-abi"))
        (root / "invalid-bitfield-align.c").write_text(
            "struct A { _Alignas(8) int bits : 1; };\n"
            "struct B { _Alignas(0) int bits : 1; };\n")
        iso_bitfield_align = sp.run([cc, "-std=c17", "-pedantic-errors", "-fsyntax-only",
                                     "invalid-bitfield-align.c"], cwd=root, env=env, text=True, capture_output=True)
        assert iso_bitfield_align.returncode == 1, iso_bitfield_align.stderr
        assert iso_bitfield_align.stderr.count("standard alignment specifier cannot be applied to a bit-field") == 2, iso_bitfield_align.stderr
        function_align = str(Path(__file__).with_name("frontend") / "gnu_function_align.c")
        run(cc, "-std=c17", "-pedantic-errors", function_align, "-o", "gnu-function-align")
        run(str(root / "gnu-function-align"))
        (root / "iso-function-align.c").write_text(
            "typedef void Function(void); int invalid = _Alignof(Function);\n")
        iso_align = sp.run([cc, "-std=c17", "-pedantic-errors", "-fsyntax-only", "iso-function-align.c"],
                           cwd=root, env=env, text=True, capture_output=True)
        assert iso_align.returncode == 1 and "function type" in iso_align.stderr, iso_align.stderr
        (root / "align-incomplete.c").write_text(
            "static_assert(alignof(long[][3]) == alignof(long));\n"
            "static_assert(alignof(const int[]) == alignof(int));\n")
        run(cc, "-std=c2y", "-pedantic-errors", "-fsyntax-only", "align-incomplete.c")
        align_compat = run(cc, "-std=c2y", "-Wpre-c2y-compat", "-fsyntax-only",
                           "align-incomplete.c", stderr=sp.PIPE)
        assert align_compat.stderr.count("incompatible with C standards before C2y") == 2, align_compat.stderr
        quiet_align = run(cc, "-std=c2y", "-Wpre-c2y-compat", "-Wno-pre-c2y-compat",
                          "-fsyntax-only", "align-incomplete.c", stderr=sp.PIPE)
        assert not quiet_align.stderr, quiet_align.stderr
        strict_old_align = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only",
                                   "align-incomplete.c"], cwd=root, env=env, text=True, capture_output=True)
        assert strict_old_align.returncode == 1, strict_old_align.stderr
        assert strict_old_align.stderr.count("is a C2y extension") == 2, strict_old_align.stderr
        (root / "bad-align.c").write_text(
            "struct incomplete; int a = alignof(struct incomplete); int b = alignof(void);\n"
            "int c = sizeof(int[]);\n")
        bad_align = sp.run([cc, "-std=c2y", "-fsyntax-only", "bad-align.c"],
                           cwd=root, env=env, text=True, capture_output=True)
        assert bad_align.returncode == 1, bad_align.stderr
        assert bad_align.stderr.count("error:") == 3, bad_align.stderr
        floating_signbit = str(Path(__file__).with_name("frontend") / "floating_signbit.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, floating_signbit, "-o", "floating-signbit")
            run(str(root / "floating-signbit"))
        (root / "signbit-invalid.c").write_text("int f(void) { return __builtin_signbit(1); }\n")
        signbit_bad = sp.run([cc, "-std=c23", "-fsyntax-only", "signbit-invalid.c"], cwd=root, env=env,
                             text=True, capture_output=True)
        assert signbit_bad.returncode == 1 and "real floating argument" in signbit_bad.stderr, signbit_bad.stderr
        complex_precision = str(Path(__file__).with_name("frontend") / "complex_precision.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, complex_precision, "-o", "complex-precision")
            run(str(root / "complex-precision"))
        (root / "complex-precision-inexact.c").write_text(
            "constexpr double _Complex wide = __builtin_complex(1.0 + 0x1p-30, -0.0);\n"
            "constexpr float _Complex narrow = wide;\n")
        precision_bad = sp.run([cc, "-std=c23", "-fsyntax-only", "complex-precision-inexact.c"],
                               cwd=root, env=env, text=True, capture_output=True)
        assert precision_bad.returncode == 1 and "not representable" in precision_bad.stderr, precision_bad.stderr
        complex_projection = str(Path(__file__).with_name("frontend") / "complex_projection.c")
        run(cc, "-std=c23", "-pedantic-errors", complex_projection, "-o", "complex-projection")
        run(str(root / "complex-projection"))
        (root / "complex-projection-invalid.c").write_text(
            "_Complex double x; void f(void) { __builtin_creal(x) = 1; }\n")
        projection_bad = sp.run([cc, "-std=c23", "-fsyntax-only", "complex-projection-invalid.c"],
                                cwd=root, env=env, text=True, capture_output=True)
        assert projection_bad.returncode == 1 and "modifiable lvalue" in projection_bad.stderr, (
            projection_bad.stderr)
        complex_incdec = str(Path(__file__).with_name("frontend") / "complex_incdec.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c2y", "-pedantic-errors", opt, complex_incdec, "-o", "complex-incdec")
            run(str(root / "complex-incdec"))
        (root / "complex-incdec-modes.c").write_text(
            "_Complex float x; void f(void) { x++; ++x; x--; --x; }\n")
        complex_c23 = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only",
                              "complex-incdec-modes.c"], cwd=root, env=env, text=True, capture_output=True)
        assert complex_c23.returncode == 1, complex_c23.stderr
        assert complex_c23.stderr.count("on complex types before C2Y") == 4, complex_c23.stderr
        run(cc, "-std=c23", "-pedantic-errors", "-Wno-c23-c2y-compat",
            "-fsyntax-only", "complex-incdec-modes.c")
        complex_compat = run(cc, "-std=c2y", "-pedantic-errors", "-Wc23-c2y-compat",
                             "-fsyntax-only", "complex-incdec-modes.c", stderr=sp.PIPE)
        assert complex_compat.stderr.count("on complex types before C2Y") == 4, complex_compat.stderr
        (root / "atomic-complex-incdec.c").write_text("_Atomic _Complex float x; void f(void) { ++x; }\n")
        bad_atomic_complex = sp.run([cc, "-std=c2y", "-fsyntax-only", "atomic-complex-incdec.c"],
                                    cwd=root, env=env, text=True, capture_output=True)
        assert bad_atomic_complex.returncode == 1 and "atomic complex increment" in bad_atomic_complex.stderr, (
            bad_atomic_complex.stderr)
        typeof_spelling = str(Path(__file__).with_name("frontend") / "typeof_unqual_spelling.c")
        for mode in ("c17", "gnu17", "c23"):
            run(cc, f"-std={mode}", "-pedantic-errors", typeof_spelling, "-o", "typeof-spelling")
            run(str(root / "typeof-spelling"))
        typeof_rvalues = str(Path(__file__).with_name("frontend") / "typeof_rvalues.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", "-pedantic-errors", opt, typeof_rvalues, "-o", "typeof-rvalues")
            run(str(root / "typeof-rvalues"))
        auto_align_typeof = str(Path(__file__).with_name("frontend") / "auto_align_typeof.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, auto_align_typeof, "-o", "auto-align-typeof")
            run(str(root / "auto-align-typeof"))
        typeof_qualifiers = str(Path(__file__).with_name("frontend") / "typeof_qualifiers.c")
        run(cc, "-std=c2y", "-pedantic-errors", typeof_qualifiers, "-o", "typeof-qualifiers")
        run(str(root / "typeof-qualifiers"))
        bad_typeof = sp.run([cc, "-std=c2y", "-DINVALID", "-fsyntax-only", typeof_qualifiers],
                             cwd=root, env=env, text=True, capture_output=True)
        assert bad_typeof.returncode == 1, bad_typeof.stderr
        assert bad_typeof.stderr.count("applied to a bit-field") == 3, bad_typeof.stderr
        atomic_qualifiers = str(Path(__file__).with_name("frontend") / "atomic_qualifiers.c")
        run(cc, "-std=c2y", "-pedantic-errors", atomic_qualifiers, "-o", "atomic-qualifiers")
        run(str(root / "atomic-qualifiers"))
        bad_atomic = sp.run([cc, "-std=c2y", "-DINVALID", "-fsyntax-only", atomic_qualifiers],
                            cwd=root, env=env, text=True, capture_output=True)
        assert bad_atomic.returncode == 1, bad_atomic.stderr
        assert bad_atomic.stderr.count("_Atomic cannot be applied to") == 7, bad_atomic.stderr
        assert bad_atomic.stderr.count("_Atomic array qualification") == 2, bad_atomic.stderr
        named_loop = str(Path(__file__).with_name("frontend") / "named_loop.c")
        strict_named = sp.run([cc, "-std=c23", "-pedantic-errors", "-fsyntax-only", named_loop],
                              cwd=root, env=env, text=True, capture_output=True)
        assert strict_named.returncode == 1, strict_named.stderr
        for jump in ("break", "continue"):
            diagnostic = f"ISO C does not support '{jump}' statement with an identifier operand before C2Y"
            assert strict_named.stderr.count(diagnostic) == 2, strict_named.stderr
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c2y", "-pedantic-errors", "-Wunused-label", opt,
                named_loop, "-o", "named-loop")
            run(str(root / "named-loop"))
        bad_named = sp.run([cc, "-std=gnu2y", "-DINVALID", "-fsyntax-only", named_loop],
                           cwd=root, env=env, text=True, capture_output=True)
        assert bad_named.returncode == 1, bad_named.stderr
        assert bad_named.stderr.count("error:") == 4, bad_named.stderr
        assert bad_named.stderr.count("'break' label does not name") == 3, bad_named.stderr
        assert "label of 'continue' refers to a switch statement" in bad_named.stderr
        restrict_fixture = str(Path(__file__).with_name("frontend") / "restrict.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c2y", "-pedantic-errors", opt, restrict_fixture, "-o", "restrict")
            run(str(root / "restrict"))
        bad_restrict = sp.run([cc, "-std=c2y", "-DINVALID", "-fsyntax-only", restrict_fixture],
                              cwd=root, env=env, text=True, capture_output=True)
        assert bad_restrict.returncode == 1, bad_restrict.stderr
        assert bad_restrict.stderr.count("error: restrict requires") == 4, bad_restrict.stderr
        assert bad_restrict.stderr.count("may not be 'restrict' qualified") == 2, bad_restrict.stderr
        assert bad_restrict.stderr.count("error: restrict array qualification") == 3, bad_restrict.stderr
        (root / "c89-restrict-identifier.c").write_text(
            "int f(int restrict);\n"
            "int f(int restrict) { return restrict + 1; }\n"
            "typedef int restrict;\n"
            "int main(void) { restrict n = 2; return f(n) != 3; }\n")
        for dialect in ("c89", "gnu89"):
            run(cc, "-std="+dialect, "-pedantic-errors", "c89-restrict-identifier.c",
                "-o", "c89-restrict-identifier")
            run(str(root / "c89-restrict-identifier"))
        (root / "c89-gnu-restrict.c").write_text("int * __restrict pointer;\n")
        run(cc, "-std=gnu89", "-pedantic-errors", "-fsyntax-only", "c89-gnu-restrict.c")
        (root / "invalid-restrict.c").write_text("int __restrict__ invalid;\n")
        invalid_ext = sp.run([cc, "-std=gnu89", "-fsyntax-only", "invalid-restrict.c"],
                             cwd=root, env=env, text=True, capture_output=True)
        assert invalid_ext.returncode == 1 and "restrict requires a pointer" in invalid_ext.stderr, invalid_ext.stderr
        (root / "invalid-restrict.c").write_text("int f(int restrict);\n")
        invalid_c99 = sp.run([cc, "-std=c99", "-pedantic-errors", "-fsyntax-only", "invalid-restrict.c"],
                             cwd=root, env=env, text=True, capture_output=True)
        assert invalid_c99.returncode == 1 and "restrict requires a pointer" in invalid_c99.stderr, invalid_c99.stderr
        (root / "c99-iso.c").write_text("char *restrict pointer;\n")
        run(cc, "-std=iso9899:1999", "-pedantic-errors", "-fsyntax-only", "c99-iso.c")
        fixture = str(Path(__file__).with_name("frontend") / "array_typedef_initializer.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, fixture, "-o", "array-typedef-init")
            run(str(root / "array-typedef-init"))
        (root / "incomplete-alias.c").write_text(
            "typedef int A[]; A x = {1, 2}; static_assert(sizeof(A));"
        )
        incomplete = sp.run([cc, "-std=c23", "-fsyntax-only", "incomplete-alias.c"],
                            cwd=root, env=env, capture_output=True, text=True)
        assert incomplete.returncode and "incomplete/non-object type" in incomplete.stderr, incomplete
        fixture = str(Path(__file__).with_name("frontend") / "gnu_sizeof_function.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, fixture, "-o", "gnu-sizeof-function")
            run(str(root / "gnu-sizeof-function"))
        for code, diagnostic in (
            ("int f(void); int x[sizeof f];", "size or alignment of incomplete/non-object type"),
            ("int f(void); int (*p)(void) = f + 1;", "invalid pointer operands"),
        ):
            (root / "non-object.c").write_text(code)
            bad = sp.run([cc, "-std=c23", "-fsyntax-only", "non-object.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and diagnostic in bad.stderr, bad
        # HACL's SIMD hash code uses an array of vectors = {0U}.
        (root / "vector-brace-elision.c").write_text(
            "typedef unsigned V __attribute__((vector_size(16))); "
            "static V zeroes[4] = {0U}; static V seq[3] = {1,2,3,4,5,6}; "
            "static struct { V v; unsigned x; } s = {1,2,3,4,7}; "
            "int main(void) { V x={8,9,10,11}; V local[3]={x,12,13,14,15}; "
            "return zeroes[3][3] || seq[0][3]!=4 || seq[1][0]!=5 || seq[1][2] || seq[2][3] "
            "|| s.v[3]!=4 || s.x!=7 || local[0][3]!=11 || local[1][3]!=15 || local[2][0]; }")
        for standard in ("c11", "gnu23"):
            for opt in ("-O0", "-O2"):
                pure_case("vector-brace-elision", "-std="+standard, "-msse2", opt, "vector-brace-elision.c")
        # GCC treats void* arithmetic as byte arithmetic also in -std=c11,
        # e.g. CPython's subtraction of performance-trampoline endpoints.
        (root / "void-step.c").write_text(
            "static char a[16]; int main(void) { void *p = a; void *q = a+7; "
            "if (q-p != 7 || p+7 != q) return 1; ++p; --q; "
            "return q-p != 5 || (q-3) != a+3; }")
        for standard in ("c11", "c17", "c23"):
            for opt in ("-O0", "-O2"):
                pure_case("void-step", "-std="+standard, opt, "void-step.c")
            for code in (
                "void *f(void *p) { return p+1; }",
                "long f(void *p, void *q) { return p-q; }",
                "void *f(void *p) { return ++p; }",
            ):
                (root / "void-step-pedantic.c").write_text(code)
                bad = sp.run([cc, "-std="+standard, "-pedantic-errors", "-fsyntax-only",
                              "void-step-pedantic.c"], cwd=root, env=env, capture_output=True, text=True)
                assert bad.returncode and "arithmetic on a void pointer is a GNU extension" in bad.stderr, bad
        fixture = str(Path(__file__).with_name("frontend") / "address_fold_static.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c23", opt, fixture, "-o", "address-fold")
            run(str(root / "address-fold"))
        for code in ('static_assert("literal" ? 1 : 0);',
                     "extern int ext; int x = &ext ? 1 : 0;"):
            (root / "address-nonconstant.c").write_text(code)
            bad = sp.run([cc, "-std=c23", "-c", "address-nonconstant.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and "constant" in bad.stderr, bad
        fixtures = Path(__file__).with_name("frontend")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=c17", opt, str(fixtures / "knr_definition.c"), "-o", "knr")
            run(str(root / "knr"))
            run(cc, "-std=c17", opt, "-DAIR_KNR_CALLEE_ONLY", "-c",
                str(fixtures / "knr_definition.c"), "-o", "knr.o")
            run(cc, "-std=c17", opt, str(fixtures / "knr_caller.c"), "knr.o", "-o", "knr-cross")
            run(str(root / "knr-cross"))
        for standard, code, diagnostic in (
            ("c17", "int f(a, a) int a; { return a; }", "duplicate parameter name"),
            ("c17", "int f(a) { return 0; }", "missing declaration"),
            ("c17", "int f(a) int b; { return 0; }", "unlisted parameter"),
            ("c17", "int f(a);", "parameter names (without types) in function declaration"),
            ("c17", "int f(float); int f(a) float a; { return 0; }", "conflicting declaration"),
            ("c17", "int f(a) int a; { return a; } int f(int,int);", "conflicting types"),
            ("c17", "int f(int); int f() { return 0; }", "conflicting declaration"),
        ):
            (root / "bad-knr.c").write_text(code)
            bad = sp.run([cc, "-std=" + standard, "-fsyntax-only", "bad-knr.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and diagnostic in bad.stderr, bad
        fixture = str(Path(__file__).with_name("frontend") / "gnu_local_labels.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, fixture, "-o", "gnu-local-labels")
            run(str(root / "gnu-local-labels"))
        for standard, code, diagnostic in (
            ("c23", "void f(void) { __label__ target; target:; }", "require GNU mode"),
            ("gnu23", "void f(void) { int x; __label__ target; target:; }", "must precede"),
            ("gnu23", "void f(void) { __label__ target, target; target:; }", "duplicate local label"),
            ("gnu23", "void f(void) { goto target; { __label__ target; target:; } }",
             "undefined label"),
            ("gnu23", "void f(void) { __label__ target; (void)&&target; }", "undefined label"),
            ("gnu23", "void f(int n) { asm goto (\"\": : : : target); int a[n]; target:; }",
             "enters scope of a variably modified identifier"),
        ):
            (root / "bad-label.c").write_text(code)
            bad = sp.run([cc, "-std=" + standard, "-fsyntax-only", "bad-label.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and diagnostic in bad.stderr, bad
        fixture = str(Path(__file__).with_name("frontend") / "gnu_computed_goto.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, fixture, "-o", "gnu-computed-goto")
            run(str(root / "gnu-computed-goto"))
            if opt == "-O2":
                shape = run("objdump", "-d", "--no-show-raw-insn", "--disassemble=dispatch",
                            "gnu-computed-goto", stdout=sp.PIPE).stdout
                # Both locals are private. Do not export their addresses
                # at function entry. Allow the frame teardown LEA into RSP.
                assert "<dispatch>:" in shape, shape
                assert not any("lea" in line and "(%rbp)," in line and ",%rsp" not in line
                               for line in shape.splitlines()), shape
        # GCC permits labels as values and indirect goto in -std=c11
        # without pedantic errors; CPython uses a static opcode jump table.
        (root / "computed-iso.c").write_text(
            "static int dispatch(int i) { static void *const targets[] = { &&a, &&b }; "
            "goto *targets[i]; a: return 17; b: return 29; } "
            "int main(void) { return dispatch(0)!=17 || dispatch(1)!=29; }")
        for standard in ("c11", "c17", "c23"):
            for opt in ("-O0", "-O2"):
                run(cc, "-std="+standard, opt, "computed-iso.c", "-o", "computed-iso")
                run(str(root / "computed-iso"))
            for code, diagnostic in (
                ("void f(void) { (void)&&l; l:; }", "taking the address of a label is non-standard"),
                ("void f(void *p) { goto *p; }", "ISO C forbids 'goto *expr;'"),
            ):
                (root / "computed-pedantic.c").write_text(code)
                bad = sp.run([cc, "-std="+standard, "-pedantic-errors", "-fsyntax-only",
                              "computed-pedantic.c"], cwd=root, env=env, capture_output=True, text=True)
                assert bad.returncode and diagnostic in bad.stderr, bad
        computed_cir = run(cc, "--emit-cir", "-std=gnu23", "-o", "-", fixture, stdout=sp.PIPE)
        assert all(op in computed_cir.stdout for op in ("label_mark", "label_addr", "indirect_jump"))
        for standard, code, diagnostic in (
            ("gnu23", "void f(void) { goto l; (void)({ l: 0; }); }", "enters a statement expression"),
            ("gnu23", "void f(void) { goto *&&l; (void)({ l: 0; }); }",
             "computed goto can enter a statement expression"),
            ("gnu23", "void f(int n) { void *p = &&l; int a[n]; goto *p; l:; }", ""),
            ("gnu23", "void f(int n) { void *p = &&l; goto *p; int a[n]; l:; }",
             "computed goto can cross a variably modified scope"),
        ):
            (root / "branch-scope.c").write_text(code)
            p = sp.run([cc, "-std=" + standard, "-fsyntax-only", "branch-scope.c"],
                       cwd=root, env=env, capture_output=True, text=True)
            if diagnostic:
                assert p.returncode and diagnostic in p.stderr, p
            else:
                assert p.returncode == 0, p
        # A computed goto must not enter even an unevaluated GNU statement
        # expression. Preserve the exact reduced case independently of GCC.
        (root / "computed-sizeof-expr.c").write_text(
            "int main(void) { sizeof(({x:{}})); goto *&&x; }\n")
        for opt in ("-O0", "-O3"):
            bad = sp.run([cc, "-std=gnu23", opt, "-c", "computed-sizeof-expr.c",
                          "-o", "computed-sizeof-expr.o"], cwd=root, env=env,
                         capture_output=True, text=True)
            assert bad.returncode == 1 and "computed goto can enter a statement expression" in bad.stderr, bad
        fixture = str(Path(__file__).with_name("frontend") / "file_asm.c")
        run(cc, "-std=gnu23", fixture, "-o", "file-asm")
        run(str(root / "file-asm"))
        fixture = str(Path(__file__).with_name("frontend") / "gnu_fixed_register.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, fixture, "-o", "fixed-register")
            run(str(root / "fixed-register"))
        for declaration, asm, diagnostic in (
            ("register long x asm(\"r12\")=1;", 'asm("" : : "a"(x));', "does not satisfy asm constraint"),
            ("register long x asm(\"r12\")=1;", 'asm("" : : "m"(x));', "does not satisfy asm constraint"),
            ("register long x asm(\"r12\")=1;", 'asm("" : : "r"(x) : "r12");', "overlapping fixed asm register"),
            ("register long x asm(\"rsp\")=1;", "", "unsupported fixed local register"),
            ("register long x asm(\"r12\")=1;", "(void)&x;", "not addressable"),
        ):
            (root / "bad-register.c").write_text("void f(void) { " + declaration + asm + " }")
            bad = sp.run([cc, "-std=gnu23", "-c", "bad-register.c"], cwd=root,
                         env=env, capture_output=True, text=True)
            assert bad.returncode and diagnostic in bad.stderr, bad
        fixture = str(Path(__file__).with_name("frontend") / "conditional_array_qualifiers.c")
        for dialect in ("gnu99", "c23"):
            for opt in ("-O0", "-O2"):
                pure_case("qualified-array-conditional", "-std=" + dialect, opt, fixture)
        for code in (
            "void f(int **a, const int **b) { (void)(1 ? a : b); }",
            "void f(int (*a)[2], const int (*b)[3]) { (void)(1 ? a : b); }",
            "void f(int *(*a)[2], const int *(*b)[2]) { (void)(1 ? a : b); }",
        ):
            (root / "incompatible-conditional.c").write_text(code)
            bad = sp.run([cc, "-std=c23", "-fsyntax-only", "incompatible-conditional.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and "incompatible conditional arms" in bad.stderr, bad
        (root / "discarded-array-qualification.c").write_text("""
int (*by_return(const int (*p)[2]))[2] { return p; }
void use(int (*p)[2]);
void all(const int (*p)[2], int (*q)[2]) {
    int (*x)[2]=p;
    const int (*ok)[2]=q;
    q=p;
    use(p);
    (void)x; (void)ok;
}
""")
        plain = run(cc, "-std=c23", "-fsyntax-only", "discarded-array-qualification.c", stderr=sp.PIPE)
        assert plain.stderr.count("warning:") == 4, plain.stderr
        for flag in ("-pedantic-errors", "-Werror"):
            bad = sp.run([cc, "-std=c23", flag, "-fsyntax-only", "discarded-array-qualification.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and bad.stderr.count("error:") == 4, bad
            for context in ("return", "initialization", "assignment", "passing argument 1 of 'use'"):
                assert context + " discards 'const' qualifier" in bad.stderr, bad.stderr
        for code in (
            "void f(int (*a)[2]) { const int (*p)[3] = a; }",
            "void f(int *(*a)[2]) { const int *(*p)[2] = a; }",
        ):
            (root / "incompatible-array-conversion.c").write_text(code)
            bad = sp.run([cc, "-std=c23", "-fsyntax-only", "incompatible-array-conversion.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and "incompatible assignment" in bad.stderr, bad
        fixtures = Path(__file__).with_name("frontend")
        (root / "asm-address.c").write_text("""
extern long x[2];
long x[2] = {19, 53};
int main(void) {
    long v; unsigned char clear;
    __asm__ volatile ("movq %a1,%0" : "=r"(v) : "i"(&x[1]));
    __asm__ volatile ("testb $4,%a1; setz %0" : "=q"(clear) : "i"(&x[1]) : "cc");
    long *address;
    __asm__ volatile ("leaq %c1(%%rip), %0" : "=r"(address) : "i"(&x[1]));
    return v != 53 || clear || address != &x[1];
}
""")
        run(cc, "-fno-pie", "-no-pie", "-O2", "asm-address.c", "-o", "asm-address")
        run(str(root / "asm-address"))
        (root / "asm-alternative.c").write_text(r"""
extern void primary(void);
extern void replacement(void);
__asm__(".text\n.primary_unused:\n");
void run_alternative(void) {
    asm volatile("740: call %c0; 741:; "
                 ".pushsection .altinstructions,\"a\"; .long 740b-.; .popsection; "
                 ".pushsection .altinstr_replacement,\"ax\"; call %c1; .popsection"
                 :: "i"(primary), "i"(replacement) : "memory");
}
""")
        run(cc,"-std=gnu23","-fno-pie","-c","asm-alternative.c","-o","asm-alternative.o")
        alt_reloc = run("readelf","-rW","asm-alternative.o",stdout=sp.PIPE).stdout
        assert "R_X86_64_PLT32" in alt_reloc and "primary - 4" in alt_reloc and "replacement - 4" in alt_reloc, alt_reloc
        frame_sources = [str(fixtures / ("frame_address_" + part + ".c"))
                         for part in ("callee", "caller")]
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, "-fno-omit-frame-pointer", *frame_sources, "-o", "frame-address")
            run(str(root / "frame-address"))
        run(cc, "-O2", "-c", frame_sources[0], "-o", "frame-address.o")
        frame = run("objdump", "-d", "--disassemble=own_frame", "frame-address.o", stdout=sp.PIPE)
        assert "push" in frame.stdout and "%rbp" in frame.stdout, frame
        assert "48 89 e5" in frame.stdout, frame  # Canonical frame encoding for objtool.
        for expr, diagnostic in (
            ("n", "depth must be an integer constant"),
            ("-1", "depth must be nonnegative"),
            ("1UL<<40", "depth must be nonnegative"),
        ):
            for builtin in ("frame_address", "return_address"):
                (root / "bad-frame.c").write_text(
                    "void *f(unsigned n) { return __builtin_" + builtin + "(" + expr + "); }"
                )
                bad = sp.run([cc, "-std=c23", "-fsyntax-only", "bad-frame.c"],
                             cwd=root, env=env, capture_output=True, text=True)
                assert bad.returncode and diagnostic in bad.stderr, bad
        fixture = str(Path(__file__).with_name("frontend") / "gnu_asm_fixed_pressure.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, fixture, "-o", "asm-fixed-pressure")
            run(str(root / "asm-fixed-pressure"))
        fixture = str(Path(__file__).with_name("frontend") / "gnu_asm_constraints.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, fixture, "-o", "asm-constraints")
            run(str(root / "asm-constraints"))
        for asm, diagnostic in (
            ('asm("" : : "I"(32));', "cannot satisfy asm constraint"),
            ('asm("" : : "K"(128));', "cannot satisfy asm constraint"),
            ('int a,b; asm("" : : "a"(a), "a"(b));', "different simultaneous asm inputs"),
            ('int a,b; asm("" : "=&a"(a) : "a"(b));', "overlapping fixed asm register"),
        ):
            (root / "bad-asm-constraint.c").write_text("void f(void) { " + asm + " }")
            bad = sp.run([cc, "-std=gnu23", "-c", "bad-asm-constraint.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and diagnostic in bad.stderr, bad
        fixture = str(Path(__file__).with_name("frontend") / "gnu_asm_decay.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, fixture, "-o", "asm-decay")
            run(str(root / "asm-decay"))
        fixture = str(Path(__file__).with_name("frontend") / "gnu_asm_symbol.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, fixture, "-o", "asm-symbol")
            run(str(root / "asm-symbol"))
            for offset in (2, 4):
                name = f"asm-symbol-{offset}"
                run(cc, "-std=gnu23", opt, f"-DSIDE_OFFSET={offset}", "-c",
                    fixture, "-o", f"{name}.o")
                rel = run("readelf", "--wide", "--relocs", f"{name}.o", stdout=sp.PIPE)
                side_relocs = rel.stdout.split("'.rela.air_symbol_test'")[1].splitlines()[:6]
                assert sum("R_X86_64_PC32" in line for line in side_relocs) == 3, rel.stdout
                run("objcopy", f"--dump-section=.text={name}.text", f"{name}.o")
            assert (root / "asm-symbol-2.text").read_bytes() == (root / "asm-symbol-4.text").read_bytes()
        for code, diagnostic in (
            ('static int a; void f(void) { asm volatile(".quad %c0" : : "i"(&a)); }',
             "symbolic asm immediate requires a side-section data directive"),
            ('void f(int *p) { asm volatile("" : : "i"(p)); }',
             "cannot satisfy asm constraint"),
            ('void f(void) { int a; asm volatile("" : : "i"(&a)); }',
             "cannot satisfy asm constraint"),
            ('static int a; void f(void) { asm volatile("" : : "i"((long)(int)(long)&a)); }',
             "cannot satisfy asm constraint"),
        ):
            (root / "bad-asm-symbol.c").write_text(code)
            bad = sp.run([cc, "-std=gnu23", "-c", "bad-asm-symbol.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and diagnostic in bad.stderr, bad
        push = str(Path(__file__).with_name("frontend") / "gnu_asm_local_push.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, "-mno-red-zone", "-fno-asynchronous-unwind-tables",
                "-c", push, "-o", "local-push.o")
            rel = run("readelf", "-rW", "local-push.o", stdout=sp.PIPE).stdout
            pushes = [line for line in rel.splitlines()
                      if "R_X86_64_32S" in line and ".text.air_local_push" in line]
            assert len(pushes) == 2, rel
            run(cc, "-no-pie", "local-push.o", "-o", "local-push")
            run(str(root / "local-push"))
        for fragment in ("pushq $external", "pushq $1f+1; 1:",
                         ".byte 0x68; .long 1f; 1:",
                         'pushq $1f; .pushsection .air_side; 1:; .popsection'):
            (root / "bad-push.c").write_text(f'void f(void){{asm("{fragment}");}}')
            bad = sp.run([cc, "-c", "bad-push.c"], cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and "inline assembler" in bad.stderr, (fragment, bad)
        fixture = str(Path(__file__).with_name("frontend") / "gnu_asm_direct_call.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, fixture, "-o", "asm-direct-call")
            run(str(root / "asm-direct-call"))
            for target in (0, 1):
                name = f"asm-direct-call-{target}"
                run(cc, "-std=gnu23", opt, f"-DUSE_ALTERNATE_ASM_TARGET={target}",
                    "-c", fixture, "-o", f"{name}.o")
                rel = run("readelf", "--wide", "--relocs", f"{name}.o", stdout=sp.PIPE)
                code_relocs = rel.stdout.split("'.rela.air_asm_calls'")[1].splitlines()[:4]
                symbol = "air_call_probe_alt" if target else "air_call_probe"
                assert any("R_X86_64_PLT32" in line and f" {symbol} - 4" in line
                           for line in code_relocs), rel.stdout
                run("objcopy", f"--dump-section=.air_asm_calls={name}.text", f"{name}.o")
            assert (root / "asm-direct-call-0.text").read_bytes() == (root / "asm-direct-call-1.text").read_bytes()
        fixture = str(Path(__file__).with_name("frontend") / "gnu_asm_call_callee_save.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, fixture, "-o", "asm-call-callee-save")
            run(str(root / "asm-call-callee-save"))
        for code, diagnostic in (
            ('void f(void) { asm volatile("call elsewhere+1"); }',
             "relocations in measured inline assembler code require an exact direct call"),
            ('void f(void) { asm volatile("jmp elsewhere"); }',
             "relocations in measured inline assembler code require an exact direct call"),
            ('void f(void) { asm volatile("callq *elsewhere@GOTPCREL(%rip)"); }',
             "relocations in measured inline assembler code require an exact direct call"),
            ('void f(long x) { register long y asm("r12")=x; '
             'asm volatile("call elsewhere" : "+r"(y) : : "r12"); }',
             "overlapping fixed asm register"),
        ):
            (root / "bad-asm-direct-call.c").write_text(code)
            bad = sp.run([cc, "-std=gnu23", "-c", "bad-asm-direct-call.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and diagnostic in bad.stderr, bad
        fixture = str(Path(__file__).with_name("frontend") / "gnu_asm_aux_goto.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, fixture, "-o", "asm-aux-goto")
            run(str(root / "asm-aux-goto"))
            for suffix in ("one", "two"):
                sec, name = f".air_aux_{suffix}", f"asm-aux-{suffix}"
                run(cc, "-std=gnu23", opt, f'-DMODEL_SECTION="{sec}"',
                    "-c", fixture, "-o", f"{name}.o")
                rel = run("readelf", "--wide", "--relocs", f"{name}.o", stdout=sp.PIPE)
                aux, rest = rel.stdout.split(f"'.rela{sec}'", 1)
                aux_lines = rest.splitlines()[2:6]
                assert len(aux_lines) == 4 and all("R_X86_64_PC32" in l for l in aux_lines), rel.stdout
                assert any(f" {sec} - 4" in line for line in aux.splitlines()), rel.stdout
                for checked in (".text", ".air_second_goto"):
                    run("objcopy", f"--dump-section={checked}={name}{checked}", f"{name}.o")
            for checked in (".text", ".air_second_goto"):
                assert (root / f"asm-aux-one{checked}").read_bytes() == (root / f"asm-aux-two{checked}").read_bytes()
        for section, body in (
            ('"ax"', "jmp elsewhere"),
            ('"ax"', "ret"),
            ('"ax"', "nop"),
            ('"a"', "jmp %l[done]"),
        ):
            (root / "bad-asm-aux-goto.c").write_text(
                'void f(void) { asm goto("jmp 6f\\n.pushsection .air_aux_no,' + section.replace('"', '\\"') +
                '\\n6: ' + body + '\\n.popsection" : : : : done); done: return; }'
            )
            bad = sp.run([cc, "-std=gnu23", "-c", "bad-asm-aux-goto.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and "verified local auxiliary jump" in bad.stderr, bad
        fixture = str(Path(__file__).with_name("frontend") / "gnu_asm_placement.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, fixture, "-o", "asm-placement")
            run(str(root / "asm-placement"))
        align_fixture = fixtures / "gnu_asm_align.c"
        for driver in ("gcc",cc):
            for opt in ("-O0","-O2"):
                run(driver,"-std=gnu11",opt,"-fno-pie","-no-pie","-fasynchronous-unwind-tables",
                    "-falign-functions=1",str(align_fixture),"-o","asm-align")
                run(str(root/"asm-align"))
        redzone_fixture = fixtures / "gnu_asm_redzone.c"
        for driver in ("gcc",cc):
            for opt in ("-O0","-O2"):
                run(driver,"-std=gnu11",opt,"-fno-asynchronous-unwind-tables",
                    "-c",str(redzone_fixture),"-o","asm-redzone.o")
                run(driver,"asm-redzone.o","-o","asm-redzone")
                run(str(root/"asm-redzone"))
                for section, want in (("att",b"{|}"),("basic",b"%{%|%}")):
                    a = f".air_{section}_escape"
                    run("objcopy",f"--dump-section={a}=escaped", "asm-redzone.o")
                    assert (root/"escaped").read_bytes() == want
                assert ".air_unused" not in run("readelf","-WS","asm-redzone.o",stdout=sp.PIPE).stdout
        for code, diagnostic in (
            ('asm("{{nop|bad}|bad}" : : :);',"nested assembly dialect alternative"),
            ('asm("{nop|bad" : : :);',"unterminated assembly dialect alternative"),
            ('asm("{jmp unresolved|nop}" : : : "redzone");',"relocations in measured inline assembler code"),
            ('asm("" : : : "unknown_zone");',"unsupported asm clobber"),
        ):
            (root/"bad-asm-dialect.c").write_text("void f(void) { "+code+" }")
            bad = sp.run([cc,"-std=gnu23","-S","bad-asm-dialect.c","-o","bad-dialect.s"],
                         cwd=root,env=env,capture_output=True,text=True)
            assert bad.returncode and diagnostic in bad.stderr,bad
        (root/"bad-redzone-cfi.c").write_text(
            'void f(void) { asm("{pushq %%rax; popq %%rax|nop}" : : : "redzone"); }')
        bad = sp.run([cc,"-std=gnu23","-fasynchronous-unwind-tables","-S",
                      "bad-redzone-cfi.c","-o","bad-redzone-cfi.s"],
                     cwd=root,env=env,capture_output=True,text=True)
        assert bad.returncode and "stack effects in unwind tables" in bad.stderr,bad
        flag_fixture = fixtures / "gnu_asm_flag.c"
        for driver in ("gcc",cc):
            for opt in ("-O0","-O2"):
                run(driver,"-std=gnu11",opt,"-fasynchronous-unwind-tables",
                    str(flag_fixture),"-o","asm-flag")
                run(str(root/"asm-flag"))
        for code, diagnostic in (
            ('int x; asm("" : "=@cca,@ccc"(x));',"alternatives not allowed"),
            ('int x; asm("" : "=@ccbad"(x));',"unknown 'asm' flag output"),
            ('float x; asm("" : "=@ccc"(x));',"invalid type for 'asm' flag output"),
            ('int x; asm("# %0" : "=@ccz"(x));',"invalid use of asm flag output"),
            ('int x; asm("" : "=@ccz"(x) : "0"(3));',"invalid tied asm constraint"),
        ):
            (root/"bad-asm-flag.c").write_text("void f(void) { "+code+" }")
            bad = sp.run([cc,"-std=gnu23","-S","bad-asm-flag.c","-o","bad-flag.s"],
                         cwd=root,env=env,capture_output=True,text=True)
            assert bad.returncode and diagnostic in bad.stderr,bad
        (root/"asm-flag-constraints.c").write_text(
            'void alternatives(void) { int x; asm("" : "=@cca,@ccc"(x)); }\n'
            'void condition(void) { int x; asm("" : "=@ccbad"(x)); }\n'
            'void single(void) { float x; asm("" : "=@ccc"(x)); }\n'
            'void real(void) { double x; asm("" : "=@ccc"(x)); }\n'
            'void record(void) { struct { int a[3]; } x; asm("" : "=@ccc"(x)); }\n')
        for stage in ("-fsyntax-only","-S"):
            path = root/"invalid-flag-output.s"
            bad = sp.run([cc,"-std=gnu23",stage,"asm-flag-constraints.c","-o",str(path)],
                         cwd=root,env=env,capture_output=True,text=True)
            assert bad.returncode and not path.exists(),bad
            lines = [row for row in bad.stderr.splitlines() if "error:" in row]
            assert len(lines)==5,lines
            expected = ["alternatives not allowed","unknown 'asm' flag output"]
            expected += ["invalid type for 'asm' flag output"] * 3
            for lineno, diagnostic in enumerate(expected,1):
                assert f":{lineno}:" in lines[lineno-1] and diagnostic in lines[lineno-1],lines
        for code, diagnostic in (
            (".align 3","must be a positive power of two"),
            (".p2align 13","exceeds 12"),
            (".balign 16,0xcc","requires default or 0x90 NOP fill"),
            (".p2align 1+4","invalid inline code alignment operands"),
            (".align 16; jmp elsewhere","relocations in measured inline assembler code"),
        ):
            (root/"bad-asm-align.c").write_text('void f(void) { asm("'+code+'"); }')
            bad = sp.run([cc,"-std=gnu23","-S","bad-asm-align.c","-o","bad-align.s"],
                         cwd=root,env=env,capture_output=True,text=True)
            assert bad.returncode and diagnostic in bad.stderr,bad
        (root / "bad-snapshot.c").write_text(
            'void f(void) { asm(".data; X=.; .int 27; X=.+2147483648; .previous"); }')
        bad = sp.run([cc, "-std=gnu23", "-c", "bad-snapshot.c"],
                     cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode and "unsupported inline asm location snapshot expression" in bad.stderr, bad
        (root / "bad-snapshot.c").write_text(
            'int external; void f(void) { asm(".data; X=.; .int 27; .previous"); '
            'asm(".set X,external"); }')
        bad = sp.run([cc, "-std=gnu23", "-c", "bad-snapshot.c"],
                     cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode and "cannot rebind a local inline asm snapshot" in bad.stderr, bad
        # Change only the independent whole-TU measurement, not the source
        # or first-pass bytes. The backend must fail on the changed span.
        real_assembler = shutil.which("as")
        wrapper = root / "alter-placement"
        wrapper.write_text(
            f"#!{sys.executable}\nimport os, re, subprocess, sys\n"
            f"args = [{real_assembler!r}, *sys.argv[1:]]\n"
            "if args[-1] != '-': os.execv(args[0], args)\n"
            "data = sys.stdin.buffer.read()\n"
            "if os.getenv('AIR_TEST_REMOVE_ANCHOR'):\n"
            "    labels = list(re.finditer(rb'\\.Lair_c23_asm_scope_[0-9]+_[0-9]+:', data))\n"
            "    if labels: data = data[:labels[-1].start()] + data[labels[-1].end():]\n"
            "elif os.getenv('AIR_TEST_SHIFT_PHASE'):\n"
            "    data = re.sub(rb'(\\.Lair_c23_asm_span_[0-9]+_b:)', rb'nop\\n\\1', data, count=1)\n"
            "else: data = re.sub(rb'(\\.Lair_c23_asm_span_[0-9]+_e:)', rb'nop\\n\\1', data, count=1)\n"
            "sys.exit(subprocess.run(args, input=data).returncode)\n"
        )
        wrapper.chmod(0o755)
        bad = sp.run([cc, "-fno-integrated-as", "-std=gnu23", "-S", fixture, "-o", "bad-layout.s"],
                     cwd=root, env=dict(env, AIRCC_AS=str(wrapper)), capture_output=True, text=True)
        assert bad.returncode and "changed its measured instruction span" in bad.stderr, bad
        bad = sp.run([cc, "-fno-integrated-as", "-std=gnu23", "-S", fixture, "-o", "bad-layout.s"],
                     cwd=root, env=dict(env, AIRCC_AS=str(wrapper), AIR_TEST_REMOVE_ANCHOR="1"),
                     capture_output=True, text=True)
        assert bad.returncode and "unresolved inline asm placement anchor" in bad.stderr, bad
        # Suppressed alignment keeps the instruction span invariant when the
        # wrapper changes only its starting phase. The phase proof must fail.
        (root/"phase.c").write_text('void f(void) { asm("nop; .p2align 8,,1; nop"); }')
        bad = sp.run([cc,"-fno-integrated-as","-std=gnu23","-S","phase.c","-o","bad-phase.s"],cwd=root,
                     env=dict(env,AIRCC_AS=str(wrapper),AIR_TEST_SHIFT_PHASE="1"),
                     capture_output=True,text=True)
        assert bad.returncode and "different alignment phase" in bad.stderr,bad
        (root / "c23-tls-valid.c").write_text(
            "extern thread_local int a[2]; thread_local int a[] = {7, 9};\n"
            "static thread_local int b; extern thread_local int b;\n"
            "int main(void){b=5;return a[1]!=9 || b!=5;}\n")
        run(cc,"-std=c23","c23-tls-valid.c","-o","c23-tls-valid")
        run(str(root / "c23-tls-valid"))
        (root / "c23-tls-repeat.c").write_text(
            "extern _Thread_local int x;\n_Thread_local int x;\n_Thread_local int x=1;\n"
            "_Thread_local int pending[];\nextern _Thread_local int pending[2];\n")
        run(cc,"-std=c17","-fsyntax-only","c23-tls-repeat.c")
        bad = sp.run([cc,"-std=c23","-c","c23-tls-repeat.c","-o","c23-tls-repeat.o"],
                     cwd=root,env=env,capture_output=True,text=True)
        assert bad.returncode and "redefinition of 'x'" in bad.stderr and "c23-tls-repeat.c:2:" in bad.stderr, bad
        assert "storage size of 'pending'" in bad.stderr and not (root/"c23-tls-repeat.o").exists(), bad
        # GNU cleanup resolves a previously declared function, not an
        # unrelated shadow or a variable holding a function pointer.
        check = root / "cleanup-decl.c"
        check.write_text("void a(int (*)[2]); int d(const int*); void g(void*);\n"
                         "void f(void){ int x[2] __attribute__((__cleanup__(a)))={0};"
                         "[[gnu::cleanup(d)]] int y=0; int *z __attribute__((cleanup(g)))=0; }\n")
        run(cc,"-std=gnu23","-Werror","-fsyntax-only",str(check))
        for source, why in (
            ("int x __attribute__((cleanup(missing)));", "not a function"),
            ("int (*h)(int*); int x __attribute__((cleanup(h)));", "not a function"),
            ("int *p __attribute__((cleanup(drop)));", "incompatible pointer"),
            ("register int x __attribute__((cleanup(drop)));", "register variable"),
            ("goto L; int x __attribute__((cleanup(drop))); L:;", "cleanup declaration"),
        ):
            check.write_text("void drop(int*); void f(void){"+source+"}\n")
            bad=sp.run([cc,"-std=gnu23","-fsyntax-only",str(check)],cwd=root,env=env,capture_output=True,text=True)
            assert bad.returncode and why in bad.stderr, bad
        cleanup = str(Path(__file__).with_name("frontend") / "cleanup_scope.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu11", "-fgnuc-version=5.1.0", opt, cleanup, "-o", "cleanup-scope")
            run(str(root / "cleanup-scope"))
        private_bool = str(Path(__file__).with_name("frontend") / "private_bool_calls.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu11", opt, "-c", private_bool, "-o", "private-bool.o")
            assert "unavailable_bool_hook" not in run("nm", "-u", "private-bool.o", stdout=sp.PIPE).stdout
            run(cc, "private-bool.o", "-o", "private-bool")
            run(str(root / "private-bool"))
        noipa = str(Path(__file__).with_name("frontend") / "gnu_noipa.c")
        def ipa_cir(*flags):
            return run(cc, "-std=c23", "-O2", "-mcmodel=kernel", "-fno-pic", "-fno-pie",
                       "--emit-cir", "-o", "-", *flags, noipa, stdout=sp.PIPE).stdout
        guarded, plain = ipa_cir(), ipa_cir("-DBARRIER=")
        def opa_body(cir, function):
            return cir.split(f"function @{function}(", 1)[1].split("\n}", 1)[0]
        for caller, callee in (("caller_empty", "empty"), ("caller_forwarder", "forwarder"),
                               ("caller_explicit", "explicit_inline")):
            assert f"@{callee}" in opa_body(guarded, caller), (caller, guarded)
            assert f"@{callee}" not in opa_body(plain, caller), (caller, plain)
        for function in ("caller_truth", "private_bool"):
            assert "branch " in opa_body(guarded, function), (function, guarded)
            assert "branch " not in opa_body(plain, function), (function, plain)
        moved = "# function section: .init.text\nfunction @plain_helper("
        assert moved not in guarded and moved in plain, (guarded, plain)
        (root / "noipa-query.c").write_text("""
#if !__has_attribute(__noipa__) || !__has_c_attribute(gnu::noipa)
#error expected GNU noipa feature detection
#endif
#if __has_c_attribute(noipa)
#error noipa is not a standard C attribute
#endif
__attribute__((noipa)) int legacy(void) { return 7; }
int main(void) { return legacy() != 7; }
""")
        for driver in (cc, "gcc"):
            run(driver, "-std=c23", "-O2", "noipa-query.c", "-o", "noipa-query")
            run(str(root / "noipa-query"))
        # Exact guarded u32 unit step carries its typed NUW witness through
        # shared Apter lowering into the existing IV-SR consumer. The wrapping
        # and mutation controls, including NULL on zero-trip paths, are legal.
        nuw_fixture = str(Path(__file__).with_name("frontend") / "guarded_u32_nuw.c")
        for nuw_mode in ("0", "1"):
            nuw_env = dict(env, AIR_CIR_GUARDED_NUW_TRIAL=nuw_mode)
            for opt in ("-O2", "-O3"):
                obj = f"guarded-u32-{nuw_mode}.o"
                sp.run([cc, "-std=c23", opt, "-fwrapv", "-c", nuw_fixture,
                        "-o", obj], cwd=root, env=nuw_env, check=True)
                if nuw_mode == "1":
                    body = run("objdump", "-d", "--disassemble=guarded_stride",
                               obj, stdout=sp.PIPE).stdout
                    assert "imul" not in body, body
                run(cc, obj, "-o", "guarded-u32")
                run(str(root / "guarded-u32"))
        fixture = str(Path(__file__).with_name("frontend") / "post_cir_inline_live.c")
        for opt in ("-O0", "-O2"):
            run(cc, "-std=gnu23", opt, "-c", fixture, "-o", "post-cir-live.o")
            symbols = run("nm", "post-cir-live.o", stdout=sp.PIPE).stdout
            for name in ("unused_dependency", "dead_leaf", "dead_chain"):
                assert name not in symbols, symbols
            for name in ("data_leaf", "asm_leaf", "explicit_root", "explicit_section", "decl_alias_leaf"):
                assert name in symbols, symbols
            run(cc, "post-cir-live.o", "-o", "post-cir-live")
            run(str(root / "post-cir-live"))
        fixture = str(Path(__file__).with_name("frontend") / "post_cir_private_live.c")
        for opt in ("-O2", "-Os"):
            run(cc,"-std=gnu23",opt,"-c",fixture,"-o","post-cir-private.o")
            symbols = run("nm", "post-cir-private.o", stdout=sp.PIPE).stdout
            assert "missing_platform_hook" not in symbols and "private_orphan" not in symbols, symbols
            for name in ("through_pointer","private_alias_target","external_asm_target","explicit_retained"):
                assert name in symbols, (name,symbols)
            run(cc,"post-cir-private.o","-o","post-cir-private")
            run(str(root / "post-cir-private"))
        fixture = str(Path(__file__).with_name("frontend") / "block_static_live.c")
        for opt in ("-O0", "-O2"):
            for live in (False, True):
                name = "block-static-live" if live else "block-static-dead"
                defines = ["-DTEST_LIVE=1"] if live else []
                run(cc, "-std=gnu23", "-fPIC", opt, *defines, "-c", fixture, "-o", f"{name}.o")
                symbols = run("readelf", "--wide", "--syms", f"{name}.o", stdout=sp.PIPE).stdout
                assert "dead_table" not in symbols, symbols
                run(cc, "-shared", "-nostdlib", "-Wl,--no-undefined", f"{name}.o", "-o", f"{name}.so")
                relocs = run("readelf", "--wide", "--relocs", f"{name}.so", stdout=sp.PIPE).stdout
                assert ("R_X86_64_RELATIVE" in relocs) == live, relocs
                if live:
                    for label in ("referenced_table", "target", ".link", "cloned_data",
                                  "scope_raw_anchor", "scope_extern_anchor", "explicit_used",
                                  "explicit_retain", "own_section"):
                        assert label in symbols, (label, symbols)
                    assert " storage_owner" not in symbols and " cloned\n" not in symbols, symbols
                    run(cc, f"{name}.o", "-o", name)
                    run(str(root / name))
        for declaration, diagnostic in (
            ("int work(void); static inline int dead(void){static int a=work();return a;}",
             "expected integer constant expression"),
            ("static _Thread_local int tls; static inline int *dead(void){static int *p=&tls;return p;}",
             "thread-local address is not a static initializer constant"),
        ):
            (root / "bad-static-init.c").write_text(declaration + "\nint main(void){return 0;}")
            bad = sp.run([cc, "-std=gnu23", "-c", "bad-static-init.c"],
                         cwd=root, env=env, capture_output=True, text=True)
            assert bad.returncode and diagnostic in bad.stderr, bad
        # These two distinct external names have the same 32-bit FNV-1a hash.
        # Grow the relocation index before using them as both calls and addresses.
        names = [f"index_pad_{i}" for i in range(48)] + [
            "same_8d927557c0ed851c", "same_a175f01734d51a39"]
        (root / "index-refs.c").write_text(
            "".join(f"extern int {n}(void);\n" for n in names)
            + "int direct(void){return " + "+".join(n + "()" for n in names) + ";}\n"
            + "int (*targets[])(void)={" + ",".join(names) + "};\n")
        (root / "index-main.c").write_text(
            "".join(f"int {n}(void){{return {i};}}\n" for i, n in enumerate(names))
            + "int direct(void); extern int (*targets[])(void);\n"
            + "int main(void){return direct()!=1225 || targets[48]()!=48 || targets[49]()!=49;}\n")
        run(cc, "-O2", "-fPIC", "-c", "index-refs.c", "-o", "index-refs.o")
        run(cc, "-O2", "index-main.c", "index-refs.o", "-o", "index-test")
        run(str(root / "index-test"))

        fixture = str(Path(__file__).with_name("frontend") / "elf_visibility.c")
        for opt in ("-O0", "-O2"):
            for role in range(4):
                run(cc, "-std=gnu23", "-fPIC", opt, f"-DROLE={role}",
                    "-c", fixture, "-o", f"visibility-{role}.o")
            symbols = run("readelf", "--wide", "--syms", "visibility-1.o", stdout=sp.PIPE).stdout
            rel = run("readelf", "--wide", "--relocs", "visibility-1.o", stdout=sp.PIPE).stdout
            for name, visibility in (("hidden_data", "HIDDEN"), ("internal_data", "INTERNAL"),
                                     ("missing_weak", "HIDDEN"), ("protected_data", "PROTECTED")):
                assert any(name in line and visibility in line for line in symbols.splitlines()), symbols
            assert "unused_hidden" not in symbols, symbols
            for name in ("hidden_data", "internal_data"):
                assert any("R_X86_64_PC32" in line and name in line for line in rel.splitlines()), rel
            # A static initializer retains its absolute relocation. For
            # preemptible/weak address loads, the explicitly requested native
            # GOT experiment uses the relaxable relocation only on full AOT.
            assert any("R_X86_64_64" in line and "hidden_data" in line for line in rel.splitlines()), rel
            external = ("R_X86_64_REX_GOTPCRELX"
                        if opt == "-O2" and env.get("AIR_EXPERIMENTAL_C_GOTPCRELX") == "1"
                        else "R_X86_64_64")
            for name in ("default_data", "missing_weak"):
                assert any(external in line and name in line for line in rel.splitlines()), rel
            run(cc, "-shared", "-nostdlib", "-Wl,--no-undefined",
                "visibility-1.o", "visibility-2.o", "-o", "libvisibility.so")
            run(cc, "-shared", "-nostdlib", "-Wl,--no-undefined",
                "visibility-3.o", "-o", "liboverride.so")
            run(cc, "visibility-0.o", str(root / "libvisibility.so"), "-o", "visibility")
            run(str(root / "visibility"))
            sp.run([str(root / "visibility"), "override"], check=True, cwd=root,
                   env=dict(env, LD_PRELOAD=str(root / "liboverride.so")))
        (root / "bad-visibility.c").write_text(
            'extern int x __attribute__((visibility("hidden"))); '
            'extern int x __attribute__((visibility("default")));')
        bad = sp.run([cc, "-std=gnu23", "-c", "bad-visibility.c"],
                     cwd=root, env=env, capture_output=True, text=True)
        assert bad.returncode and "conflicting ELF visibility" in bad.stderr, bad
        branch_fixture = str(Path(__file__).with_name("frontend") / "branch_conditions.c")
        run(cc, "-std=gnu23", branch_fixture, "-o", "branch-conditions")
        run(str(root / "branch-conditions"))
        flow = run(cc, "-std=gnu23", "--emit-cir", "-o", "-", branch_fixture, stdout=sp.PIPE)
        branch = flow.stdout.split("function @only_branch(", 1)[1].split("\n}", 1)[0]
        assert "local ptr" not in branch and "store " not in branch, branch
        assert branch.count("branch %") == 3 and branch.count("load i32 volatile") == 3, branch
        cir = run(cc, "--emit-cir", "-o", "-", "calc.c", stdout=sp.PIPE)
        assert cir.stdout.startswith("c23-cir 1\n") and "function @answer(i32)" in cir.stdout
        # SHL is not commutative: the bitfield-extract fold
        # ((x >> c) & m) << c -> x & (m << c) must not fire for
        # 1 << ((x >> c) & m) just because the shift count happens to equal c.
        (root / "shift-masked.c").write_text(
            "#include <stdio.h>\n"
            "#include <stdint.h>\n"
            "struct S { uint32_t a; uint16_t b; uint8_t c; int32_t d; };\n"
            "static uint32_t garr[64];\n"
            "static uint64_t garr64[32];\n"
            "static struct S gs = { 0x11111111u, 0x2222u, 0x33u, -44 };\n"
            "static uint32_t g0 = 0x12345678u;\n"
            "int main(void) {\n"
            "    uint32_t acc = 0x811c9dc5u;\n"
            "    uint32_t v0 = 0x12345678u, v1 = 0x9e3779b9u, v2 = 0xdeadbeefu;\n"
            "    uint64_t w0 = 0x0123456789abcdefull;\n"
            "    uint8_t b0 = 0x5au;\n"
            "    uint16_t h0 = 0xbeefu;\n"
            "    int32_t s0 = -1234567;\n"
            "    (void)v0; (void)v1; (void)v2; (void)w0; (void)b0; (void)h0; (void)s0;\n"
            "    uint64_t w = ((1ull) << ((((w0) >> ((1ull & 63ull))) & 63ull)));\n"
            "    w ^= w >> 29;\n"
            "    w *= 0xff51afd7ed558ccdull;\n"
            "    uint32_t r = (uint32_t)(w >> 32) ^ (uint32_t)w;\n"
            "    acc = acc * 31u + r;\n"
            "    printf(\"%08x %08x %08x %08x\\n\", acc, g0, gs.a ^ (uint32_t)gs.d,\n"
            "           garr[3] ^ garr[17] ^ (uint32_t)garr64[5]);\n"
            "    return 0;\n"
            "}\n")
        for opt in ("-O0", "-O1", "-O2", "-O3", "-Os", "-Oz"):
            run(cc, "-std=c23", opt, "shift-masked.c", "-o", "shift-masked")
            got = run(str(root / "shift-masked"), stdout=sp.PIPE).stdout
            assert got == "94ac710e 12345678 eeeeeec5 00000000\n", (opt, got)
        run_pure_cases()
        bad = sp.run([cc, "-emit-llvm", "main.c", "-o", "forbidden.ll"], cwd=root,
                     env=env, capture_output=True, text=True)
        assert bad.returncode and not (root / "forbidden.ll").exists(), bad


if __name__ == "__main__":
    main()
