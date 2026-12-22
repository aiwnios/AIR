#!/bin/sh
# Usage: test_risc_f32.sh path/to/airc [aarch64|rv64]
set -eu
airc=$(realpath "${1:?pass the airc executable}")
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
cat > air_math.air <<'AIR'
air 3
fn air_math f32 f32 %a f32 %b
    .reg .f32 %sum, %out;
    add.f32 %sum, %a, %b;
    sub.f32 %out, %sum, %a;
    ret %out;
AIR
cat > air_load_store.air <<'AIR'
air 3
fn f f32 u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = load f32 0 0 0 36 0
3 = fneg f32 2 0 0 0 0
4 = store u64 1 3 0 36 0
ret 3
AIR
# C comparisons: unordered is true only for NE. Exercise all six predicates at both widths.
for width in f32 f64; do
    pred=0
    for cc in eq ne lt le gt ge; do
        cat > "air_${width}_${cc}.air" <<AIR
air 3
fn f bool $width $width
block 0
0 = arg $width 0 0 0 0 0
1 = arg $width 0 0 0 0 1
2 = fcmp bool 0 1 0 $pred 0
ret 2
AIR
        pred=$((pred+1))
    done
done
cat > air_round.air <<'AIR'
air 3
fn f f32 f64
block 0
0 = arg f64 0 0 0 0 0
1 = fconvert f32 0 0 0 0 0
ret 1
AIR
cat > air_extend.air <<'AIR'
air 3
fn f f64 f32
block 0
0 = arg f32 0 0 0 0 0
1 = fconvert f64 0 0 0 0 0
ret 1
AIR
cat > air_bits.air <<'AIR'
air 3
fn f u64 f32
block 0
0 = arg f32 0 0 0 0 0
1 = bitcast_f2i u64 0 0 0 0 0
ret 1
AIR
cat > air_call.air <<'AIR'
air 3
fn f f32 u64 f32 f32
callarg 1 1
callarg 2 1
call 0 2 1 0 0 0 0 -1 0 0
block 0
0 = arg u64 0 0 0 0 0
1 = arg f32 0 0 0 0 1
2 = arg f32 0 0 0 0 2
3 = call f32 0 0 0 0 0
ret 3
AIR
cat > air_many.air <<'AIR'
air 3
fn f f32 f32 f32 f32 f32 f32 f32 f32 f32 f32 f32
block 0
0 = arg f32 0 0 0 0 8
1 = arg f32 0 0 0 0 9
2 = fadd f32 0 1 0 0 0
ret 2
AIR
{
    printf 'air 3\nfn f f32 u64 f32 f32 f32 f32 f32 f32 f32 f32 f32 f32\n'
    for i in 1 2 3 4 5 6 7 8 9 10; do printf 'callarg %s 1\n' "$i"; done
    printf 'call 0 10 1 0 0 0 0 -1 0 0\nblock 0\n0 = arg u64 0 0 0 0 0\n'
    for i in 1 2 3 4 5 6 7 8 9 10; do printf '%s = arg f32 0 0 0 0 %s\n' "$i" "$i"; done
    printf '11 = call f32 0 0 0 0 0\nret 11\n'
} > air_call_many.air
# Hot loop: a promoted F64 frame word and three F64 AirVars are simultaneously live.
# A call in the loop makes the variables eligible for callee-saved registers.
cat > air_frame_and_vars.air <<'AIR'
air 3
fn f f64 f64 f64 f64 f64 u64
frame 8 0 0
slot f64
slot f64
slot f64
slot u64
slot f64
call 0 0 0 0 0 0 0 -1 0 0
block 0
0 = arg f64 0 0 0 0 0
1 = arg f64 0 0 0 0 1
2 = arg f64 0 0 0 0 2
3 = arg f64 0 0 0 0 3
4 = arg u64 0 0 0 0 4
5 = frame_addr u64 0 0 0 0 -8
6 = store f64 5 0 0 40 0
7 = vset f64 1 0 0 0 0
8 = vset f64 2 0 0 0 1
9 = vset f64 3 0 0 0 2
10 = vset u64 4 0 0 0 3
next
block 1
11 = vget u64 0 0 0 0 3
12 = call u64 11 0 0 0 0
13 = vget f64 0 0 0 0 0
14 = vget f64 0 0 0 0 1
15 = vget f64 0 0 0 0 2
16 = fadd f64 13 14 0 0 0
17 = fadd f64 16 15 0 0 0
18 = vset f64 17 0 0 0 4
jnz 12 1
block 2
19 = frame_addr u64 0 0 0 0 -8
20 = load f64 19 0 0 40 0
21 = vget f64 0 0 0 0 4
22 = fadd f64 20 21 0 0 0
ret 22
AIR
cat > air_to_int.air <<'AIR'
air 3
fn f i64 f32
block 0
0 = arg f32 0 0 0 0 0
1 = f2i i64 0 0 0 0 0
ret 1
AIR
cat > air_from_uint.air <<'AIR'
air 3
fn f f32 u64
block 0
0 = arg u64 0 0 0 0 0
1 = u2f f32 0 0 0 0 0
ret 1
AIR
for width in i8 u8 i16 u16 i32 u32; do
    {
      printf 'air 3\nfn f %s %s %s\nblock 0\n' "$width" "$width" "$width"
      printf '0 = arg %s 0 0 0 0 0\n1 = arg %s 0 0 0 0 1\n' "$width" "$width"
      printf '2 = add %s 0 1 0 0 0\nret 2\n' "$width"
    } > "air_$width.air"
done
cat > air_i8_ninth.air <<'AIR'
air 3
fn f i64 i8 i8 i8 i8 i8 i8 i8 i8 i8
block 0
0 = arg i8 0 0 0 0 8
1 = copy i64 0 0 0 0 0
ret 1
AIR
cat > air_call_i8.air <<'AIR'
air 3
fn f i64 u64 i8
callarg 1 0
call 0 1 0 0 0 0 0 -1 0 0
block 0
0 = arg u64 0 0 0 0 0
1 = arg i8 0 0 0 0 1
2 = call i64 0 0 0 0 0
ret 2
AIR
for target in ${2:-aarch64 rv64}; do
    case "$target" in
      aarch64)
        triple=aarch64-linux-gnu; flags=
        qemu=${QEMU_AARCH64:-qemu-aarch64}
        start='bl test
mov x8, #93
svc #0'
        ;;
      rv64)
        triple=riscv64-linux-gnu; flags='-march=rv64gc -mabi=lp64d'
        qemu=${QEMU_RISCV64:-qemu-riscv64}
        start='call test
li a7, 93
ecall'
        ;;
      *) echo "bad target: $target" >&2; exit 2 ;;
    esac
    printf '.text\n.globl _start\n_start:\n%s\n' "$start" > code.s
    for input in *.air; do
      name=${input%.air}
      "$airc" emit "$target" "$input" "$name.bin"
      printf '.p2align 2\n.globl %s\n%s:\n.incbin "%s.bin"\n' "$name" "$name" "$name" >> code.s
    done
    # flags is a fixed list selected above, intentionally shell-split.
    ${CLANG:-clang} -target "$triple" $flags -ffreestanding -fno-stack-protector \
         -ffp-contract=off -O2 -nostdlib -static -fuse-ld=lld \
         "$dir/risc_f32_payload.c" code.s -o run
    if "$qemu" ./run; then
      printf '%s: native f32 and narrow integer ABI tests passed\n' "$target"
    else
      status=$?
      echo "$target: scalar test failed (status $status)" >&2
      exit "$status"
    fi
    rm -f ./*.bin
done
