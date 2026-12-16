/* A heap task can outlive the root FFI invocation which first ran it.
 * Suspend two guest calls deep, retire the root, overwrite its stack and
 * resume the saved task from a fresh native entry. A generic SetJmp pad
 * cannot do this: its scope identifies the retired native activation. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "air/air.h"
#include "air/e2k.h"
#include "../src/e2k_bridge.h"
#include "../src/e2k_thunk.h"

#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define ARG(n) {.op=AIR_ARG, .imm=(n)}
#define IMM(n) {.op=AIR_IMM, .imm=(uintptr_t)(n)}
#define CALL(fn,site) {.op=AIR_CALL, .a=(fn), .aux=(site)}
#define RET(first,last,id) {.start=(first), .end=(last), .result=(id), .exit=AIR_RET}
#define FN(v,b,n) {AIR_LITERAL(v,b), .argc=(n), .param_f64=(uint8_t[2]){0}}

enum { STACK = 65536, STRIDE = 4096, CODE = 4*STRIDE, PAIRS = 100 };
typedef struct {
  uint8_t *entry;
  size_t len;
} Image;

static uint8_t *heap, *root;
static Image child, parent, scheduler;
static AirE2kTaskContext task_ctx, root_ctx;
static uint64_t resumed, callback_count, root_scope[2];

static Image compile(uint8_t *dst, AirFunction *f) {
  AirMachineCode code = {0};
  assert(!((uintptr_t)dst & (STRIDE-1)));
  assert(air_compile_detailed(AIR_TARGET_E2K, f, &code, NULL, NULL));
  assert(code.size && code.size <= STRIDE);
  Image image = {dst, code.size};
  memcpy(dst, code.bytes, code.size);
  air_machine_code_dispose(&code);
  return image;
}

static int inside(Image i, uint64_t pc) {
  return pc >= (uintptr_t)i.entry && pc - (uintptr_t)i.entry < i.len;
}

static uint64_t probe(uint64_t value) {
  AirE2kEntry *e = air_e2k_thread()->active;
  assert(e && !e->parent && e->native_scope == root_scope[1]);
  assert(e->scope == task_ctx.guest.scope && e->thread->fs == (uintptr_t)&task_ctx);
  assert(e->stack_hi == (uintptr_t)(heap+STACK) && e->sp >= (uintptr_t)heap);
  assert(value == 43); /* 6 * 7 saved over TaskSave, plus its resumed result. */
  assert(inside(child, air_e2k_caller(e, 0, e->sp, e->stack_hi)));
  assert(inside(parent, air_e2k_caller(e, 1, e->sp, e->stack_hi)));
  assert(!air_e2k_caller(e, 2, e->sp, e->stack_hi));
  ++callback_count;
  return value + 100;
}

static int64_t switch_task(const int64_t *words) {
  AirE2kThread *t = air_e2k_thread();
  uintptr_t pad = (uintptr_t)words[0];
  assert(pad == (uintptr_t)&task_ctx || pad == (uintptr_t)&root_ctx);
  t->fs = pad; /* The fixture identifies each task by its scheduler pad. */
  assert(air_e2k_task_restore(t->active, (const void *)pad, words[1], words[2]));
  return 0; /* The gate consumes t->pending after this native return. */
}

static void prepare(uint8_t *code) {
  uintptr_t gate = (uintptr_t)air_e2k_native_thunk;
  uint8_t *callback = code, *restore = code + 256;
  assert(air_e2k_thunk(callback, 256, gate, (uintptr_t)probe, 1, 0));
  assert(air_e2k_thunk(restore, 256, gate, (uintptr_t)switch_task, 3, AIR_E2K_THUNK_STK));

  /* Child: save the task pad and suspend to the root. On resumption verify
   * the live scalar result and caller PCs in a native probe, then return. */
  AirValue x[] = {
    ARG(0), ARG(1), {.op=AIR_MUL,.a=0,.b=1}, IMM(&task_ctx), IMM(air_e2k_guest_task_save),
    CALL(4,0), {.op=AIR_ADD,.a=2,.b=5}, {.op=AIR_VSET,.a=6},
    IMM(&root_ctx), IMM(restore), IMM(root), IMM(root+STACK), CALL(9,1), IMM(0xdead),
    {.op=AIR_VGET}, IMM(callback), CALL(15,2)
  };
  AirBlock xb[] = {{.end=8,.exit=AIR_JNZ,.result=5,.target=2}, RET(8,14,13), RET(14,17,16)};
  AirE2kStats stats = {0};
  AirFunction f = FN(x,xb,2);
  f.ncalls = 3;
  f.calls = (AirCall[]){{.nargs=1},{.nargs=3,.arg_start=1},{.nargs=1,.arg_start=4}};
  f.ncall_args = 5;
  f.call_args = (AirCallArg[]){{.val=3},{.val=8},{.val=10},{.val=11},{.val=14}};
  f.nvars = 1;
  f.vars = (AirVar[]){{.type=AIR_I64}};
  f.e2k_stats = &stats;
  child = compile(code+STRIDE, &f);
  assert(stats.caller_saves.stores + stats.spills.stores);

  /* Parent: publish the child's result before returning to the second root. */
  AirValue y[] = {
    IMM(6), IMM(7), IMM(child.entry), CALL(2,0), IMM(&resumed), {.op=AIR_STORE,.a=4,.b=3,.aux=8},
    IMM(&root_ctx), IMM(restore), IMM(root), IMM(root+STACK), CALL(7,1), IMM(0xbeef)
  };
  AirBlock yb[] = {RET(0,12,11)};
  f = (AirFunction)FN(y,yb,0);
  f.ncalls = 2;
  f.calls = (AirCall[]){{.nargs=2},{.nargs=3,.arg_start=2}};
  f.ncall_args = 5;
  f.call_args = (AirCallArg[]){{.val=0},{.val=1},{.val=6},{.val=8},{.val=9}};
  parent = compile(code+2*STRIDE, &f);

  /* Each invocation saves its own root pad before switching to the same
   * heap task. Read ARG(0) after the transfer to exercise incoming homes. */
  AirValue z[] = {
    IMM(&root_ctx), IMM(air_e2k_guest_task_save), CALL(1,0),
    IMM(&task_ctx), IMM(restore), IMM(heap), IMM(heap+STACK), CALL(4,1), IMM(0xbad),
    ARG(0)
  };
  AirBlock zb[] = {{.end=3,.exit=AIR_JNZ,.result=2,.target=2}, RET(3,9,8), RET(9,10,9)};
  f = (AirFunction)FN(z,zb,1);
  f.ncalls = 2;
  f.calls = (AirCall[]){{.nargs=1},{.nargs=3,.arg_start=1}};
  f.ncall_args = 4;
  f.call_args = (AirCallArg[]){{.val=0},{.val=3},{.val=5},{.val=6}};
  scheduler = compile(code+3*STRIDE, &f);
  assert(!mprotect(code, CODE, PROT_READ|PROT_EXEC));
  __builtin___clear_cache((char *)code, (char *)code+CODE);
}

int main(void) {
  heap = aligned_alloc(16, STACK);
  root = aligned_alloc(16, STACK);
  assert(heap && root);
  uint8_t *code = mmap(NULL, CODE, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(code != MAP_FAILED);
  prepare(code);
  AirE2kThread *t = air_e2k_thread();
  for (unsigned i = 0; i < PAIRS; ++i) {
    memset(heap, 0xa5, STACK);
    resumed = 0;
    air_e2k_make_context(&task_ctx, (uintptr_t)parent.entry, (uintptr_t)(heap+STACK));
    for (unsigned j = 0; j < 2; ++j) {
      AirE2kEntry e;
      memset(root, 0xcc+j, STACK);
      int64_t arg = 13 + i*2 + j;
      assert(air_e2k_entry_begin(&e, t, (uintptr_t)scheduler.entry, (uintptr_t)(root+STACK),
                                 0, (uintptr_t)air_e2k_guest_leave, 1, &arg));
      e.native_lo = (uintptr_t)root;
      t->fs = (uintptr_t)&root_ctx;
      root_scope[j] = e.scope;
      if (j) assert(root_scope[1] != root_scope[0]);
      int64_t result = air_e2k_gateway(&e);
      assert(air_e2k_entry_end(&e) == AIR_E2K_ENTRY_DONE && result == arg);
      assert(!t->active && !t->pending.pc && t->fs == (uintptr_t)&root_ctx);
      assert(task_ctx.owner == t->owner && task_ctx.task == (uintptr_t)&task_ctx);
      const AirE2kContext *c = &task_ctx.guest;
      assert(c->scope && c->scope != root_scope[j] && inside(child, c->pc));
      assert(c->stack_hi == (uintptr_t)(heap+STACK));
      assert(c->sp >= (uintptr_t)heap && c->fp >= c->sp && c->fp < c->stack_hi);
      assert(resumed == (j ? 143 : 0));
      for (unsigned k = 0; k < 64; ++k)
        assert(heap[k] == 0xa5 && root[k] == (uint8_t)(0xcc+j));
    }
  }
  assert(callback_count == PAIRS);
#if AIR_E2K_PROFILE
  /* Three saves (two roots, one child), four switches and five native
   * imports per pair. Only the child switch and probe run two frames deep. */
  const AirE2kProfile *p = &t->stats;
  assert(p->entries == 2*PAIRS && !p->callbacks && p->active_peak == 1);
  assert(p->task_saves == 3*PAIRS && p->saves == 3*PAIRS);
  assert(p->switches == 4*PAIRS && p->transfers == 4*PAIRS);
  assert(p->fresh == PAIRS && p->rebinds == PAIRS);
  assert(p->ffi == 5*PAIRS && p->ffi_max_depth == 2);
  assert(p->depth[1] == 3*PAIRS && p->depth[2] == 2*PAIRS);
  assert(!p->incomplete_walks && !p->rejected && !p->propagated && !p->stale);
  assert(!p->jumps && !p->polls && !p->stops);
#endif
  assert(!munmap(code, CODE));
  free(heap);
  free(root);
  printf("e2k: %u root entries, %u detached task resumes and FFI backtraces passed\n",
         2*PAIRS, PAIRS);
  return 0;
}
