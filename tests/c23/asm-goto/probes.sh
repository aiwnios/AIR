#!/bin/sh
set -eu
candidate=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Exact invocations' C snippets from Linux v6.12 adc21867 init/Kconfig:107,112.
printf '%s\n' 'int foo(int x) { asm goto ("": "=r"(x) ::: bar); return x; bar: return 0; }' |
    "$candidate" -std=gnu11 -x c - -c -o "$tmp/output.o"
printf '%s\n' 'int foo(int *x) { asm goto (".long (%l[bar]) - .": "+m"(*x) ::: bar); return *x; bar: return 0; }' |
    "$candidate" -std=gnu11 -x c - -c -o "$tmp/tied-output.o"

cat > "$tmp/multi-section.c" <<'EOF_BAD'
int fail(void) {
    asm goto ("1: .pushsection .test_aux,\"ax\"\n jmp %l[yes]" ::: : yes);
    return 0;
yes:
    return 1;
}
EOF_BAD
cat > "$tmp/bad-label.c" <<'EOF_BAD'
int fail(void) {
    asm goto ("jmp %l[missing]" ::: : yes);
    return 0;
yes:
    return 1;
}
EOF_BAD
cat > "$tmp/enters-vla.c" <<'EOF_BAD'
int f(int n) {
    asm goto ("jmp %l[inside]" ::: : inside);
    int a[n];
inside:
    return sizeof a;
}
EOF_BAD
cat > "$tmp/enters-vm.c" <<'EOF_BAD'
int f(int n) {
    asm goto ("jmp %l[inside]" ::: : inside);
    typedef int Row[n];
inside:
    return sizeof(Row);
}
EOF_BAD
for s in multi-section bad-label enters-vla enters-vm; do
    if "$candidate" -std=gnu11 -c "$tmp/$s.c" -o "$tmp/bad.o" 2>"$tmp/$s.log"; then
        printf 'FAIL: unsupported or invalid %s accepted\n' "$s" >&2
        exit 1
    fi
done
grep -q 'unbalanced inline assembler .pushsection without .popsection' "$tmp/multi-section.log"
grep -q 'unknown asm goto label' "$tmp/bad-label.log"
grep -Eq 'variably modified|variable-length array' "$tmp/enters-vla.log"
grep -Eq 'variably modified|variable-length array' "$tmp/enters-vm.log"
