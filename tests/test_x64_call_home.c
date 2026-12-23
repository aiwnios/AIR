/* A distant use of a stable VGET must have the same call/loop code as an
 * adjacent use. Reassigning the slot, however, must preserve the snapshot. */
#undef NDEBUG
#include "air/air.h"
#include "air/text.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

static unsigned regalloc_flags;

static AirMachineCode compile(AirTarget abi, unsigned gap, int overwrite) {
  char text[8192];
  char *p = text;
  p += sprintf(p, "air 3\nfn f u64 u64 u64\n");
  /* More slots than nonvolatile registers enables loop-weighted homes on
   * both ABIs; the only active homes are value, callback and result. */
  for (int i = 0; i < 8; i++) p += sprintf(p, "slot u64\n");
  p += sprintf(p, "call 0 0 0 0 0 0 0 -1 0 0\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
    "2 = vset u64 0 0 0 0 0\n3 = vset u64 1 0 0 0 1\nnext\nblock 1\n"
    "4 = vget u64 0 0 0 0 0\n5 = vget u64 0 0 0 0 1\n"
    "6 = call u64 5 0 0 0 0\n");
  unsigned i = 7;
  for (unsigned j = 0; j < gap; j++) p += sprintf(p, "%u = nop u64 0 0 0 0 0\n", i++);
  if (overwrite) p += sprintf(p, "%u = vset u64 6 0 0 0 0\n", i++);
  /* if (!(old + callback())) repeat, then return (old + callback()) ^ current. */
  unsigned sum = i++;
  p += sprintf(p, "%u = add u64 4 6 0 0 0\n%u = vset u64 %u 0 0 0 2\n",
               sum, i++, sum);
  unsigned cond = i++;
  p += sprintf(p, "%u = zero u64 %u 0 0 0 0\njnz %u 1\nblock 2\n", cond, sum, cond);
  unsigned cur = i++, saved = i++;
  p += sprintf(p, "%u = vget u64 0 0 0 0 0\n%u = vget u64 0 0 0 0 2\n"
               "%u = xor u64 %u %u 0 0 0\nret %u\n", cur, saved, i, cur, saved, i);
  AirTextProgram *program = air_text_parse(text, p - text, NULL);
  AirMachineCode code = {0};
  assert(program);
  air_text_function(program)->x64_opt_flags |= regalloc_flags;
  assert(air_compile(abi, air_text_function(program), &code));
  air_text_free(program);
  return code;
}

static uint64_t replies[2];
static unsigned calls;
static uint64_t callback(void) { assert(calls < 2); return replies[calls++]; }
static uint64_t __attribute__((ms_abi)) callback_ms(void) { return callback(); }

/* A late ARG still denotes the entry value. Test CL overwritten by a
 * variable shift, and XMM0 overwritten by a call returning a double. */
static double number(void) { return 6.25; }
static double __attribute__((ms_abi)) number_ms(void) { return 6.25; }

enum LateCase { LATE_SHIFT, LATE_FLOAT, ENTRY_BACKEDGE };
static void late_arguments(AirTarget abi, enum LateCase kind) {
  char text[1024];
  int ms = abi == AIR_TARGET_X64_WIN64;
  if (kind == LATE_FLOAT) {
    snprintf(text,sizeof text,
      "air 3\nfn f f64 f64 u64\nslot f64\ncall 0 0 1 0 0 0 0 -1 0 0\n"
      "block 0\n0 = arg u64 0 0 0 0 1\n1 = call f64 0 0 0 0 0\n"
      "2 = vset f64 1 0 0 0 0\nnext\nblock 1\n"
      "3 = arg f64 0 0 0 0 0\n4 = vget f64 0 0 0 0 0\n"
      "5 = fadd f64 3 4 0 0 0\nret 5\n");
  } else if (kind == ENTRY_BACKEDGE) {
    snprintf(text,sizeof text,
      "air 3\nfn f u64 u64 u64 u64 u64\nslot u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 %d\n1 = arg u64 0 0 0 0 1\n"
      "2 = load u64 1 0 0 8 0\n3 = imm u64 0 0 0 0 1\n"
      "4 = add u64 2 3 0 0 0\n5 = store u64 1 4 0 8 0\n"
      "6 = imm u64 0 0 0 0 3\n7 = shl u64 6 4 0 0 0\n"
      "8 = add u64 7 0 0 0 0\n9 = vset u64 8 0 0 0 0\n"
      "10 = zero u64 2 0 0 0 0\njnz 10 0\nblock 1\n"
      "11 = vget u64 0 0 0 0 0\nret 11\n", ms ? 0 : 3);
  } else {
    snprintf(text,sizeof text,
      "air 3\nfn f u64 u64 u64 u64 u64\nslot u64\n"
      "block 0\n0 = arg u64 0 0 0 0 1\n1 = arg u64 0 0 0 0 2\n"
      "2 = shl u64 0 1 0 0 0\n3 = vset u64 2 0 0 0 0\nnext\nblock 1\n"
      "4 = arg u64 0 0 0 0 %d\n5 = vget u64 0 0 0 0 0\n"
      "6 = add u64 4 5 0 0 0\nret 6\n", ms ? 0 : 3);
  }
  AirTextProgram *p = air_text_parse(text,strlen(text),NULL);
  AirMachineCode code = {0};
  assert(p);
  air_text_function(p)->x64_opt_flags |= regalloc_flags;
  assert(air_compile(abi,air_text_function(p),&code));
  void *mem = mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem != MAP_FAILED);
  memcpy(mem,code.bytes,code.size);
  assert(mprotect(mem,code.size,PROT_READ|PROT_EXEC) == 0);
  if (kind == LATE_FLOAT) {
    double (*fn)(double,uintptr_t) = mem;
    double (__attribute__((ms_abi)) *volatile win)(double,uintptr_t) = mem;
    for (int j = -5; j < 5; j++) {
      double arg = j + 0.125;
      assert((ms ? win(arg,(uintptr_t)number_ms) : fn(arg,(uintptr_t)number)) == arg+6.25);
    }
  } else {
    uint64_t (*fn)(uint64_t,uint64_t,uint64_t,uint64_t) = mem;
    uint64_t (__attribute__((ms_abi)) *volatile win)(uint64_t,uint64_t,uint64_t,uint64_t) = mem;
    if (kind == ENTRY_BACKEDGE) {
      uint64_t count = 0;
      uint64_t got = ms ? win(101,(uintptr_t)&count,0,179) : fn(101,(uintptr_t)&count,0,179);
      assert(count == 2 && got == (ms ? 101u : 179u) + 12);
    } else for (unsigned j = 0; j < 64; j++)
      assert((ms ? win(101,3,j,179) : fn(101,3,j,179)) ==
             (UINT64_C(3) << j) + (ms ? 101u : 179u));
  }
  assert(munmap(mem,code.size) == 0);
  air_machine_code_dispose(&code);
  air_text_free(p);
}

/* Check the native tag's shape independently of the C producer. A plain
 * zero-byte asm record has no tag and does not qualify as a label. */
static void elf_label_contract(void) {
  for (unsigned variant=0;variant<5;variant++) {
    AirValue v[]={{.op=AIR_RAW_ASM,.type=AIR_U64},
                  {.op=AIR_IMM,.type=AIR_U64,.imm=5}};
    AirBlock block={.start=0,.end=2,.exit=AIR_RET,.result=1};
    AirRawAsm mark={.nrelocs=1,.x64_fragment=AIR_X64_FRAGMENT_ELF_LABEL};
    if(variant==1) mark.bytes=(const uint8_t *)"";
    if(variant==2) mark.nrelocs=0;
    if(variant==3) mark.reloc_start=1;
    AirFunction f={.v=v,.nv=2,.vcap=2,.block=&block,.nb=1,.bcap=1,
                   .asms=&mark,.nasms=1,.asmcap=1};
    AirRelocs rel={0}; AirMachineCode code={0}; AirCompileError error={0};
    int ok=air_compile_detailed(variant==4 ? AIR_TARGET_X64_WIN64 : AIR_TARGET_X64_SYSV,
                                &f,&code,&rel,&error);
    if(variant) {
      assert(!ok && error.message);
    } else {
      assert(ok && rel.count==1 && rel.items[0].kind==AIR_RELOC_RAW &&
             rel.items[0].id==0 && rel.items[0].count==1 && rel.items[0].site<code.size);
    }
    air_machine_code_dispose(&code);
    air_relocs_dispose(&rel);
  }
}

int main(void) {
  elf_label_contract();
  for(int mode=0;mode<2;mode++) {
  regalloc_flags=mode?AIR_X64_OPT_GLOBAL_REGALLOC:0;
  for (int abi = AIR_TARGET_X64_SYSV; abi <= AIR_TARGET_X64_WIN64; abi++) {
    late_arguments((AirTarget)abi,LATE_SHIFT);
    late_arguments((AirTarget)abi,LATE_FLOAT);
    late_arguments((AirTarget)abi,ENTRY_BACKEDGE);
    for (int overwrite = 0; overwrite <= 1; overwrite++) {
      AirMachineCode short_code = compile(abi, 0, overwrite);
      /* Exercise the bounded forward scan and the reverse scan, including
       * the exact 32-record block threshold in either overwrite variant. */
      static const unsigned gaps[] = {14, 23, 24, 25, 26, 35, 65};
      for (unsigned j = 0; j < sizeof gaps / sizeof gaps[0]; j++) {
        AirMachineCode code = compile(abi, gaps[j], overwrite);
        if(!regalloc_flags) assert(code.size == short_code.size && !memcmp(code.bytes, short_code.bytes, code.size));
        void *mem = mmap(NULL, code.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
        assert(mem != MAP_FAILED);
        memcpy(mem, code.bytes, code.size);
        assert(mprotect(mem, code.size, PROT_READ|PROT_EXEC) == 0);
        uint64_t (*fn)(uint64_t, uintptr_t) = mem;
        uint64_t (__attribute__((ms_abi)) *volatile ms)(uint64_t, uintptr_t) = mem;
        for (uint64_t n = 1; n <= 256; n++) {
          uint64_t x = n * UINT64_C(0xe7037ed1a0b428db);
          int repeat = n & 1;
          replies[0] = repeat ? -x : x;
          replies[1] = 0;
          calls = 0;
          uint64_t old = overwrite && repeat ? replies[0] : x;
          uint64_t last = replies[repeat];
          uint64_t expected = (old + last) ^ (overwrite ? last : old);
          uint64_t got = abi == AIR_TARGET_X64_WIN64 ?
              ms(x, (uintptr_t)callback_ms) : fn(x, (uintptr_t)callback);
          assert(got == expected && calls == (unsigned)(1 + repeat));
        }
        assert(munmap(mem, code.size) == 0);
        air_machine_code_dispose(&code);
      }
      air_machine_code_dispose(&short_code);
    }
  }
  }
  return 0;
}
