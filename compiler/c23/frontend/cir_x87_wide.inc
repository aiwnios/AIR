/* Extended-precision casts share the 16-byte little-endian scalar slot with
   wide integer lowering. Internal helper calls take pointer arguments only;
   no public >64-bit argument/return ABI is required for these conversions. */
static bool xwide(CirType t){
  return t.kind==CIR_INT && t.bits>64 && t.bits<=128;
}
static const char *xwide_from(XL *x,bool uns){
  const char *power=pow2(x,64);
  const char *negative=uns?"":"test %rdx,%rdx\njns 1f\n"
    "mov $1,%r8d\nneg %rdx\nneg %rax\nsbb $0,%rdx\n1:\n";
  /* FILD converts a signed 64-bit limb exactly. Correct its sign by adding
     2^64 where necessary, then scale the high limb. The final addition
     rounds the exact wide integer once in the default extended format.
     Apply the sign before adding, so directed rounding uses the right sign. */
  return basic(x,uns?"from_u128":"from_i128",format(
    "mov (%%rsi),%%rax\nmov 8(%%rsi),%%rdx\nxor %%r8d,%%r8d\n%s"
    "push %%rdx\npush %%rax\nfildq 8(%%rsp)\ntest %%rdx,%%rdx\njns 2f\nfldt %s(%%rip)\nfaddp\n"
    "2: fldt %s(%%rip)\nfmulp\ntest %%r8d,%%r8d\njz 3f\nfchs\n"
    "3: fildq (%%rsp)\ntest %%rax,%%rax\njns 4f\nfldt %s(%%rip)\nfaddp\n"
    "4: test %%r8d,%%r8d\njz 5f\nfchs\n5: faddp\nfstpt (%%rdi)\nadd $16,%%rsp",
    negative,power,power,power));
}
static const char *xwide_to(XL *x){
  /* For a normal finite x87 value, value = explicit_significand *
     2^(biased_exponent - 16383 - 63). Truncating is just a shift, with
     negative results negated after the fractional bits have been removed.
     C leaves overflow (including infinity and NaN) outside this contract. */
  return basic(x,"to_i128_bits",
    "movzwl 8(%rsi),%r8d\nmov %r8d,%ecx\nand $32767,%ecx\nsub $16383,%ecx\n"
    "xor %eax,%eax\nxor %edx,%edx\ncmp $127,%ecx\nja 4f\n"
    "mov (%rsi),%rax\nsub $63,%ecx\njs 1f\n"
    "cmp $64,%ecx\nje 2f\nshld %cl,%rax,%rdx\nshl %cl,%rax\njmp 3f\n"
    "1: neg %ecx\nshr %cl,%rax\njmp 3f\n2: mov %rax,%rdx\nxor %eax,%eax\n"
    "3: test $32768,%r8d\njz 4f\nneg %rdx\nneg %rax\nsbb $0,%rdx\n"
    "4: mov %rax,(%rdi)\nmov %rdx,8(%rdi)");
}
static void xwide_cast_to_ext(XL *x,CirId dst,CirId src,CirType t){
  t.flags&=~(CIR_ATOMIC|CIR_VOLATILE);
  CirId slot=local(x,16,0);
  push(x,(CirInst){.op=CIR_STORE,.type=t,.a=slot,.b=src},0);
  call(x,xwide_from(x,!!(t.flags&CIR_UNSIGNED)),vo,(CirId[]){dst,slot},2,0);
}
static void xwide_cast_from_ext(XL *x,CirId src,CirType t,CirId id){
  t.flags&=~(CIR_ATOMIC|CIR_VOLATILE);
  CirId slot=local(x,16,0);
  call(x,xwide_to(x),vo,(CirId[]){slot,src},2,0);
  push(x,(CirInst){.op=CIR_LOAD,.type=t,.a=slot},id);
}
