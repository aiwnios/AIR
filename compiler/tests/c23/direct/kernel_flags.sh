#!/bin/sh
# Usage: kernel_flags.sh /absolute/path/to/aircc
set -eu
cc=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cat >"$tmp/args.c" <<'SRC'
struct Big{long a,b,c; char data[80];};
long consume(struct Big b){b.c+=4;return b.a+b.b+b.c+b.data[11];}
int main(void){struct Big b={1,2,3,{[11]=5}};return consume(b)!=15||b.c!=3;}
SRC
"$cc" --emit-cir "$tmp/args.c" -o "$tmp/base.cir"
"$cc" -fconserve-stack --emit-cir "$tmp/args.c" -o "$tmp/small.cir"
grep -q 'local ptr64 bytes=104' "$tmp/base.cir"
awk '/function @consume/{p=1} /^}/{p=0} p' "$tmp/small.cir" >"$tmp/consume.cir"
if grep -q 'local ptr64 bytes=104' "$tmp/consume.cir"; then
    echo "conserve-stack unexpectedly duplicates aggregate storage" >&2
    exit 1
fi
"$cc" -falign-functions=32 -fverbose-asm -S "$tmp/args.c" -o "$tmp/args.s"
grep -q 'p2align 5' "$tmp/args.s"
grep -q '# AIR native function' "$tmp/args.s"
"$cc" -fconserve-stack "$tmp/args.c" -o "$tmp/args"
"$tmp/args"
printf '#if UNKNOWN_FLAG\nint x;\n#endif\n' >"$tmp/u.c"
"$cc" -E -Wundef "$tmp/u.c" 2>"$tmp/u.log"
grep -q 'UNKNOWN_FLAG.*Wundef' "$tmp/u.log"
printf 'char *x=__DATE__;\n' >"$tmp/d.c"
if "$cc" -E -Werror=date-time "$tmp/d.c" >"$tmp/d.log" 2>&1; then
    echo "time-dependent build unexpectedly passed -Werror=date-time" >&2
    exit 1
fi
grep -q 'expansion of __DATE__.*Werror=date-time' "$tmp/d.log"
printf 'int f();\n' >"$tmp/s.c"
if "$cc" -std=gnu11 -fsyntax-only -Werror=strict-prototypes "$tmp/s.c" >"$tmp/s.log" 2>&1; then
    echo "unprototyped function unexpectedly passed -Werror=strict-prototypes" >&2
    exit 1
fi
grep -q 'lacks a prototype' "$tmp/s.log"
# A static non-PIC kernel may reference linker-defined symbols only as
# arguments to stubs for disabled facilities. Normal PIC and weak definitions
# remain interposable, and reaching a stub may still evaluate its arguments.
cat >"$tmp/noop.c" <<'SRC'
extern int absent[], absent_obj, present;
static void local_stub(int *p) {}
__attribute__((noinline)) void stub(int *p, _Bool enabled) {}
__attribute__((weak)) void overridable(int *p) {}
int touched;
static int *effect(void) { ++touched; return &present; }
void use_stubs(void) {
    stub(absent, 1); local_stub(&absent_obj);
    overridable(&present); stub(effect(), 0);
}
SRC
"$cc" -mcmodel=kernel -fno-pic -c "$tmp/noop.c" -o "$tmp/kernel-noop.o"
if nm -u "$tmp/kernel-noop.o" | grep -Eq ' (absent|absent_obj)$'; then
    echo "kernel empty call retained an unused linker symbol" >&2; exit 1
fi
nm "$tmp/kernel-noop.o" | grep -Eq ' T stub$'
"$cc" -fPIC -c "$tmp/noop.c" -o "$tmp/pic-noop.o"
nm -u "$tmp/pic-noop.o" | grep -qw absent
cat >"$tmp/host.c" <<'SRC'
int touched_expected, present;
extern int touched;
void overridable(int *p) { touched_expected = p == &present; }
void use_stubs(void);
int main(void) {
    use_stubs();
    return !(touched == 1 && touched_expected);
}
SRC
"${HOSTCC:-cc}" -no-pie "$tmp/host.c" "$tmp/kernel-noop.o" -o "$tmp/noop"
"$tmp/noop"
