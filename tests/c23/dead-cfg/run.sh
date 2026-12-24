#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for compiler in "$cc" "$ref"; do
    for opt in -O0 -O2; do
        "$compiler" -std=gnu99 "$opt" -c "$base/test.c" -o "$tmp/t.o"
        if nm -u "$tmp/t.o" | grep -qw undefined_function; then exit 1; fi
        "$ref" "$tmp/t.o" -o "$tmp/test"
        "$tmp/test"
    done
done

# GCC, like the kernel build, needs optimization to remove disabled hooks.
printf '%s\n' 'int replaceable(void){return 1;}' > "$tmp/override.c"
"$ref" -c "$tmp/override.c" -o "$tmp/override.o"
for compiler in "$cc" "$ref"; do
    "$compiler" -std=gnu99 -O2 -c "$base/predicate.c" -o "$tmp/p.o"
    if nm -u "$tmp/p.o" | grep -qw unavailable; then exit 1; fi
    "$ref" "$tmp/p.o" "$tmp/override.o" -o "$tmp/test"
    "$tmp/test"
done

# A dead ordinary instruction must not emit a relocation to disabled data.
for compiler in "$cc" "$ref"; do
    "$compiler" -std=gnu11 -O2 -c "$base/asm-address.c" -o "$tmp/address.o"
    if nm -u "$tmp/address.o" | grep -qw missing_layout; then exit 1; fi
    "$ref" "$tmp/address.o" -o "$tmp/address"
    "$tmp/address"
done

# Exact operandless traps cannot root an otherwise CFG-dead basic or
# extended asm block. Keep active traps and side effects/alternate entries.
for compiler in "$cc" "$ref"; do
    for opt in -O0 -Os; do
        "$compiler" -std=gnu11 "$opt" -c "$base/asm-trap.c" -o "$tmp/trap.o"
        if nm -u "$tmp/trap.o" | grep -qw missing_in_dead_trap; then exit 1; fi
        objdump -d --disassemble=live_trap "$tmp/trap.o" | grep -qw int3
        "$ref" "$tmp/trap.o" -o "$tmp/trap"
        "$tmp/trap"
    done
done

# AIR preserves opaque assembler contracts: a separate TU can read a global
# object supplied by a measured side-section fragment after a return.
"$cc" -std=gnu11 -O2 -c "$base/asm-contract.c" -o "$tmp/contract.o"
printf '%s\n' 'extern const unsigned char air_dead_asm_value, air_dead_extended_value, air_dead_trap_value; int main(void){return air_dead_asm_value!=73||air_dead_extended_value!=42||air_dead_trap_value!=29;}' > "$tmp/read.c"
"$ref" "$tmp/read.c" "$tmp/contract.o" -o "$tmp/contract"
"$tmp/contract"
# Opaque assembler in otherwise unreachable code still publishes its marker,
# but a C short-circuit must not retain the missing helper's address.
"$cc" -std=gnu11 -O2 -c "$base/short-circuit.c" -o "$tmp/short.o"
nm -g "$tmp/short.o" | grep -qw guard_marker
if nm -u "$tmp/short.o" | grep -qw missing; then exit 1; fi
"$ref" "$tmp/short.o" -o "$tmp/short"
"$tmp/short"

# Disabled enum predicates used by Hyper-V must not retain optional symbols.
for compiler in "$cc" "$ref"; do
    "$compiler" -std=gnu11 -O2 -c "$base/enum-none.c" -o "$tmp/enum.o"
    if nm -u "$tmp/enum.o" | grep -qw unavailable; then exit 1; fi
    "$ref" "$tmp/enum.o" -o "$tmp/enum"
    "$tmp/enum"
done

# Check the actual ELF placement in kernel mode, not merely an IR annotation.
# Private direct-call chains may inherit init lifetime; ordinary, address-
# taken, assembler-visible, explicitly placed and retained functions may not.
for model in kernel small; do
    # Test lifetime propagation for out-of-line definitions, independently of
    # ordinary source inlining. The forwarding check below exercises inlining.
    "$cc" -std=gnu11 -O2 -fno-inline -fno-pie -mcmodel="$model" -c "$base/init-lifetime.c" -o "$tmp/lifetime.o"
    objdump -t "$tmp/lifetime.o" > "$tmp/lifetime.sym"
    section_of() { awk -v sym="$1" '$3=="F" && $NF==sym {print $4}' "$tmp/lifetime.sym"; }
    want=.text
    if test "$model" = kernel; then want=.init.text; fi
    for func in leaf chain; do test "$(section_of "$func")" = "$want"; done
    for func in shared addressed retained asm_named alternate runtime; do
        test "$(section_of "$func")" = .text
    done
    test "$(section_of placed)" = .custom.text
    test "$(section_of boot)" = .init.text
done

# A tiny inline forwarder called from a resident explicitly annotated kernel
# section must make its guarded call there, not in an accidental .text helper.
# An explicitly noinline wrapper keeps its real out-of-line call.
"$cc" -std=gnu11 -O2 -mcmodel=kernel -fno-pie -c "$base/init-forward.c" -o "$tmp/forward.o"
objdump -r -j .ref.text "$tmp/forward.o" > "$tmp/forward.rel"
grep -Eq '[[:space:]]combine([+-]|$)' "$tmp/forward.rel"
grep -Eq '[[:space:]]wrapped([+-]|$)' "$tmp/forward.rel"
if grep -Eq '[[:space:]]duplicate([+-]|$)' "$tmp/forward.rel"; then exit 1; fi
cat >"$tmp/forward-driver.c" <<'DRIVER'
extern int resident(int *,int *);
int combine(int a,int b,int c){return a*2+b+c;}
int main(void){int a=5,b=1;return resident(&a,&b)!=35 || a!=6 || b!=2;}
DRIVER
"$ref" -no-pie "$tmp/forward-driver.c" "$tmp/forward.o" -o "$tmp/forward"
"$tmp/forward"

# Constant ?: must neither force a merge slot nor erase opaque assembler
# in an unchosen GNU statement-expression; both arms are still type checked.
for compiler in "$cc" "$ref"; do
    "$compiler" -std=gnu11 -O2 "$base/constant-conditional.c" -o "$tmp/constant-conditional"
    "$tmp/constant-conditional"
done
"$cc" -std=gnu11 -O2 -c "$base/constant-conditional.c" -o "$tmp/conditional.o"
if nm -u "$tmp/conditional.o" | grep -qw unavailable; then exit 1; fi
nm "$tmp/conditional.o" | grep -qw air_dead_arm_marker
"$(dirname "$cc")/airc23-fe" -std=gnu11 -O2 --emit-cir "$base/constant-conditional.c" -o "$tmp/conditional.cir"
sed -n '/^function @selected(/,/^}/p' "$tmp/conditional.cir" >"$tmp/conditional-body"
grep -q 'call u32 @next' "$tmp/conditional-body"
if grep -Eq 'local ptr|jump bb|branch ' "$tmp/conditional-body"; then exit 1; fi
printf '%s\n' 'struct S {int a;}; int check(void){return 1?2:(struct S){3};}' >"$tmp/bad-conditional.c"
if "$cc" -std=c23 -O2 -c "$tmp/bad-conditional.c" -o "$tmp/bad-conditional.o" 2>"$tmp/bad-conditional.err"; then exit 1; fi
grep -q 'incompatible conditional arms' "$tmp/bad-conditional.err"
