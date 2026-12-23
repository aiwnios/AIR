#define _XOPEN_SOURCE 700
#include "live_run.h"
#include "dwarf_unwind.h"
#include "elf_debug.h"
#include "live_process.h"
#include "live_symbols.h"

#if defined(AIR_ENABLE_REFLECTION)
#include "holyc_sidecar.h"
#endif
#include <ctype.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { AIRDB_MAX_JIT_MAPS = 32, AIRDB_MAX_BT_FRAMES = 32 };

typedef struct {
  AirdbJitMap *items;
  unsigned count;
#if defined(AIR_ENABLE_REFLECTION)
  struct HolyFrameLocals {
    unsigned count;
    AirdbJitLocalMap vars[AIRDB_JIT_LOCAL_CAP];
  } *records;
  AirReflectRegistry *registry;
#endif
} JitMapTable;

static int regular(const char *path) {
  struct stat st;
  return path && !stat(path,&st) && S_ISREG(st.st_mode);
}
static int directory(const char *path) {
  struct stat st;
  return path && !stat(path,&st) && S_ISDIR(st.st_mode);
}
static int under(const char *dir, const char *path) {
  size_t n = strlen(dir);
  return !strncmp(dir,path,n) && (n == 1 || path[n] == '/');
}

/* Drain all non-blocking SEQPACKET JIT maps currently queued on the child
 * socket. Why drain at both SIGSTOP and breakpoint/step stops: HolyC compiles
 * functions in source order, so a caller defined after the callee is published
 * between SIGSTOP and the breakpoint hit. */
static void drain_jit_maps(int sock, JitMapTable *tbl) {
  union { AirdbJitMap line; AirdbJitLocalMap local; } packet;
  for (;;) {
    ssize_t got = recv(sock, &packet, sizeof packet, MSG_DONTWAIT | MSG_TRUNC);
    if (got <= 0) break;
    if (got == sizeof packet.line && airdb_jit_map_valid(&packet.line)) {
      if (tbl->count < AIRDB_MAX_JIT_MAPS) tbl->items[tbl->count++] = packet.line;
      continue;
    }
#if defined(AIR_ENABLE_REFLECTION)
    /* The authenticated child sends locals immediately after the associated
     * line map. Drop orphaned, over-capacity and truncated packets. */
    if (got != sizeof packet.local || !tbl->records || !tbl->count ||
        !airdb_jit_local_valid(&packet.local)) continue;
    unsigned i = tbl->count - 1;
    const AirdbJitMap *line = &tbl->items[i];
    struct HolyFrameLocals *locals = &tbl->records[i];
    if (line->base == packet.local.base && line->size == packet.local.size &&
        locals->count < AIRDB_JIT_LOCAL_CAP)
      locals->vars[locals->count++] = packet.local;
#endif
  }
}

static const AirdbJitMap *find_jit_target(const JitMapTable *tbl, const char *source, const char *fn) {
  for (unsigned i = 0; i < tbl->count; ++i)
    if (!strcmp(tbl->items[i].source, source) && !strcmp(tbl->items[i].name, fn))
      return &tbl->items[i];
  return NULL;
}

static void symbolize_jit_pc(const JitMapTable *tbl, uint64_t pc, AirdbFrame *out) {
  *out = (AirdbFrame){.pc = pc, .source = "", .function = ""};
  for (unsigned i = 0; i < tbl->count; ++i) {
    const AirdbJitMap *m = &tbl->items[i];
    if (pc >= m->base && pc - m->base < m->size) {
      out->source = m->source;
      out->function = m->name;
      out->line = airdb_pc_line(m, pc);
      out->function_offset = (uint32_t)(pc - m->base);
      return;
    }
  }
}

static void symbolize_elf_pc(const ElfDbg *db, uint64_t load_bias, uint64_t pc, AirdbFrame *out) {
  *out = (AirdbFrame){.pc = pc, .source = "", .function = ""};
  if (pc < load_bias) return;
  const char *fn = "", *src = "";
  uint32_t line = 0, off = 0;
  if (elf_dbg_pc(db, pc - load_bias, &fn, &src, &line, &off)) {
    out->function = fn;
    out->source = src;
    out->line = line;
    out->function_offset = off;
  }
}

/* Walk the x86-64 %rbp frame-pointer chain without requiring libunwind.
 * Why strict monotonic bounds (next_rbp > rbp, 8-byte aligned, <= 32 frames):
 * host/runtime frames above guest code or leaf frames without frame pointers
 * can contain non-frame values in %rbp; monotonic ascending checks guarantee
 * termination and avoid bogus cycles. */
static unsigned collect_backtrace_jit(TraceChild *child, const AirdbRegisters *regs,
                                      const JitMapTable *tbl, AirdbFrame *frames) {
  unsigned n = 0;
  symbolize_jit_pc(tbl, regs->rip, &frames[n++]);
  uint64_t rbp = regs->rbp;
  while (n < AIRDB_MAX_BT_FRAMES && rbp && (rbp & 7u) == 0) {
    uint64_t next_rbp = 0, ret_rip = 0;
    if (!trace_read_u64(child, rbp, &next_rbp) || !trace_read_u64(child, rbp + 8, &ret_rip)) break;
    if (!ret_rip) break;
    /* Subtract 1 from return PC so call-site attribution lands inside the call instruction. */
    symbolize_jit_pc(tbl, ret_rip - 1, &frames[n++]);
    if (next_rbp <= rbp || next_rbp - rbp > (16u * 1024u * 1024u)) break;
    rbp = next_rbp;
  }
  return n;
}

typedef struct {
  TraceChild *child;
} ElmMemReader;

static int elf_read_mem(void *ctx, uint64_t addr, void *buf, size_t len) {
  ElmMemReader *r = ctx;
  return trace_read_mem(r->child, addr, buf, len) == len;
}

static AirdbCfi *open_eh_cfi(const ElfDbg *db, uint64_t load_bias) {
  const uint8_t *data = NULL;
  size_t size = 0;
  uint64_t addr = 0;
  if (!elf_dbg_eh_frame(db, &data, &size, &addr)) return NULL;
  return airdb_cfi_open(data, size, addr, load_bias);
}

/* Walk the stack using DWARF CFI (.eh_frame) when available, falling back to
 * the x86-64 %rbp chain for images or frames the CFI cannot describe.  This
 * keeps backtraces correct for -O2 code compiled without frame pointers. */
static unsigned collect_backtrace_elf(TraceChild *child, const AirdbRegisters *regs,
                                      const ElfDbg *db, uint64_t load_bias,
                                      AirdbCfi *cfi, AirdbFrame *frames) {
  unsigned n = 0;
  AirdbRegisters cur = *regs;
  ElmMemReader reader = {child};
  symbolize_elf_pc(db, load_bias, cur.rip, &frames[n++]);
  while (n < AIRDB_MAX_BT_FRAMES) {
    uint64_t cfa = 0;
    AirdbRegisters caller;
    if (cfi && airdb_cfi_unwind(cfi, cur.rip, &cur, elf_read_mem, &reader,
                                &cfa, &caller)) {
      if (!caller.rip) break;
      symbolize_elf_pc(db, load_bias, caller.rip - 1, &frames[n++]);
      cur = caller;
      continue;
    }
    /* Fallback: strict monotonic %rbp chain (see collect_backtrace_jit). */
    uint64_t rbp = cur.rbp;
    while (n < AIRDB_MAX_BT_FRAMES && rbp && (rbp & 7u) == 0) {
      uint64_t next_rbp = 0, ret_rip = 0;
      if (!trace_read_u64(child, rbp, &next_rbp) || !trace_read_u64(child, rbp + 8, &ret_rip)) break;
      if (!ret_rip) break;
      symbolize_elf_pc(db, load_bias, ret_rip - 1, &frames[n++]);
      if (next_rbp <= rbp || next_rbp - rbp > (16u * 1024u * 1024u)) break;
      rbp = next_rbp;
    }
    break;
  }
  return n;
}

int airdb_live_run(const char *exe, const char *boot, const char *script, const char *source,
                   const char *function, uint32_t line, int show_registers, int show_backtrace,
                   AirdbReport report, const char **error) {
  int result = 0;
  TraceChild child = {.socket=-1};
  AirdbRegisters snapshot;
  AirdbRegisters *capture = (show_registers || show_backtrace) ? &snapshot : NULL;
  AirdbFrame frames[AIRDB_MAX_BT_FRAMES];
  JitMapTable maps = {.items = calloc(AIRDB_MAX_JIT_MAPS, sizeof *maps.items)};
  char *full_exe = realpath(exe,NULL), *full_src = realpath(source,NULL), *full_boot = realpath(boot,NULL);
  char *full_script = NULL;
  size_t n = strlen(script);
  *error = "out of memory";
  if (!maps.items) goto done;
  *error = "need local Aiwnios executable, boot directory, and HolyC sources under that directory";
  if (!regular(full_exe) || access(full_exe,X_OK) || !regular(full_src) || !directory(full_boot) ||
      !under(full_boot,full_src) || strlen(full_src) >= AIRDB_JIT_SOURCE_CAP ||
      n < 4 || n > 255 || script[0] == '-' || strchr(script,'/') || strcmp(script+n-3,".HC") ||
      !*function || strlen(function) >= AIRDB_JIT_NAME_CAP || !line) goto done;
  char rel[AIRDB_JIT_SOURCE_CAP];
  int pathlen = snprintf(rel,sizeof rel,"%s/%s",full_boot,script);
  if (pathlen < 0 || (size_t)pathlen >= sizeof rel) goto done;
  full_script = realpath(rel,NULL);
  if (!regular(full_script) || !under(full_boot,full_script)) goto done;

  if (!trace_spawn(&child,full_exe,full_boot,script,full_src,function,error)) goto done;
  const pid_t pid = child.pid;
  report(&(AirdbEvent){.kind=AIRDB_LAUNCH,.pid=pid});
  *error = "Aiwnios did not publish the selected Tier-0 HolyC function";
  if (!trace_continue(&child) || trace_wait(&child) != SIGSTOP) goto done;
  drain_jit_maps(child.socket, &maps);
  const AirdbJitMap *target = find_jit_target(&maps, full_src, function);
  if (!target) goto done;

  uint64_t bp;
  *error = "requested line has no exact emitted row in the selected function";
  if (!airdb_exact_line(target,line,&bp)) goto done;
  unsigned long original;
  *error = "unable to set an x64 breakpoint in the launched child";
  if (!trace_breakpoint(&child,bp,&original)) goto done;
  *error = "launched child did not hit the requested breakpoint";
  if (!trace_continue(&child) || trace_wait(&child) != SIGTRAP ||
      !trace_rewind_breakpoint(&child,bp,capture)) goto done;
  *error = "unable to restore the breakpoint instruction";
  if (!trace_restore(&child,bp,original)) goto done;
  drain_jit_maps(child.socket, &maps);
  unsigned bt_count = show_backtrace ? collect_backtrace_jit(&child, capture, &maps, frames) : 0;
  report(&(AirdbEvent){
    .kind=AIRDB_BREAKPOINT,.pid=pid,.source=full_src,.function=function,
    .line=line,.function_offset=(uint32_t)(bp-target->base),
    .registers=show_registers ? capture : NULL,
    .frames=bt_count ? frames : NULL,.frame_count=bt_count
  });

  uint64_t pc = 0;
  uint32_t next = 0;
  unsigned i;
  for (i = 1; i <= 4096; ++i) {
    *error = "launched child stopped unexpectedly during single-step";
    if (!trace_instruction(&child) || trace_wait(&child) != SIGTRAP ||
        !trace_step_pc(&child,&pc,capture)) goto done;
    next = airdb_pc_line(target,pc);
    *error = "source step left the selected function or its mapped instructions";
    if (!next) goto done;
    if (next != line) break;
  }
  *error = "no different source row within the instruction step limit";
  if (i > 4096) goto done;
  drain_jit_maps(child.socket, &maps);
  bt_count = show_backtrace ? collect_backtrace_jit(&child, capture, &maps, frames) : 0;
  report(&(AirdbEvent){
    .kind=AIRDB_STEP,.pid=pid,.source=full_src,.function=function,
    .line=next,.function_offset=(uint32_t)(pc-target->base),.instructions=i,
    .registers=show_registers ? capture : NULL,
    .frames=bt_count ? frames : NULL,.frame_count=bt_count
  });

  *error = "launched Aiwnios did not exit successfully after the source step";
  if (!trace_continue(&child) || trace_wait(&child) != 0 ||
      !WIFEXITED(child.status) || WEXITSTATUS(child.status)) goto done;
  report(&(AirdbEvent){.kind=AIRDB_EXIT,.pid=pid});
  *error = NULL;
  result = 1;
done:
  trace_close(&child);
  free(maps.items);
  free(full_exe); free(full_src); free(full_boot); free(full_script);
  return result;
}

int airdb_live_run_elf(const char *exe, const char *source, const char *function, uint32_t line,
                       int show_registers, int show_backtrace,
                       AirdbReport report, const char **error) {
  int result = 0;
  TraceChild child = {.socket=-1};
  ElfDbg *db = NULL;
  AirdbCfi *cfi = NULL;
  AirdbRegisters snapshot;
  AirdbRegisters *capture = (show_registers || show_backtrace) ? &snapshot : NULL;
  AirdbFrame frames[AIRDB_MAX_BT_FRAMES];
  char *full_exe = realpath(exe,NULL);
  *error = "need local executable, function name, and positive line number";
  if (!regular(full_exe) || access(full_exe,X_OK) || !function || !*function || !line) goto done;

  db = elf_dbg_open(full_exe, error);
  if (!db) goto done;

  uint64_t static_bp = 0;
  uint32_t bp_off = 0;
  const char *resolved_src = "";
  *error = "requested line has no exact emitted row in the selected ELF function";
  if (!elf_dbg_exact_line(db, source, function, line, &static_bp, &bp_off, &resolved_src)) goto done;

  if (!trace_spawn_elf(&child, full_exe, error)) goto done;
  const pid_t pid = child.pid;
  report(&(AirdbEvent){.kind=AIRDB_LAUNCH,.pid=pid});

  ElfDbgStats st = elf_dbg_stats(db);
  uint64_t load_bias = 0;
  if (st.elf_type == 3 /* ET_DYN / PIE */) {
    *error = "cannot determine PIE load bias from /proc/<pid>/auxv";
    if (!st.phdr_vaddr || !trace_pie_load_bias(&child, st.phdr_vaddr, &load_bias)) goto done;
  }

  cfi = open_eh_cfi(db, load_bias);
  uint64_t bp = load_bias + static_bp;
  unsigned long original = 0;
  *error = "unable to set an x64 breakpoint in the launched ELF child";
  if (!trace_breakpoint(&child, bp, &original)) goto done;
  *error = "launched ELF child did not hit the requested breakpoint";
  if (!trace_continue(&child) || trace_wait(&child) != SIGTRAP ||
      !trace_rewind_breakpoint(&child, bp, capture)) goto done;
  *error = "unable to restore the breakpoint instruction";
  if (!trace_restore(&child, bp, original)) goto done;
  unsigned bt_count = show_backtrace ? collect_backtrace_elf(&child, capture, db, load_bias, cfi, frames) : 0;
  report(&(AirdbEvent){
    .kind=AIRDB_BREAKPOINT,.pid=pid,.source=resolved_src,.function=function,
    .line=line,.function_offset=bp_off,
    .registers=show_registers ? capture : NULL,
    .frames=bt_count ? frames : NULL,.frame_count=bt_count
  });

  uint64_t pc = 0;
  uint32_t next_line = 0, step_off = 0;
  const char *step_src = resolved_src;
  unsigned i;
  for (i = 1; i <= 4096; ++i) {
    *error = "launched ELF child stopped unexpectedly during single-step";
    if (!trace_instruction(&child) || trace_wait(&child) != SIGTRAP ||
        !trace_step_pc(&child, &pc, capture)) goto done;
    const char *cur_fn = "", *cur_src = "";
    uint32_t cur_line = 0, cur_off = 0;
    *error = "source step left the selected function or its mapped instructions";
    if (pc < load_bias || !elf_dbg_pc(db, pc - load_bias, &cur_fn, &cur_src, &cur_line, &cur_off) ||
        strcmp(cur_fn, function) != 0 || !cur_line) goto done;
    if (cur_line != line) {
      next_line = cur_line;
      step_off = cur_off;
      step_src = cur_src;
      break;
    }
  }
  *error = "no different source row within the instruction step limit";
  if (i > 4096) goto done;
  bt_count = show_backtrace ? collect_backtrace_elf(&child, capture, db, load_bias, cfi, frames) : 0;
  report(&(AirdbEvent){
    .kind=AIRDB_STEP,.pid=pid,.source=step_src,.function=function,
    .line=next_line,.function_offset=step_off,.instructions=i,
    .registers=show_registers ? capture : NULL,
    .frames=bt_count ? frames : NULL,.frame_count=bt_count
  });

  *error = "launched ELF child did not exit successfully after the source step";
  if (!trace_continue(&child) || trace_wait(&child) != 0 ||
      !WIFEXITED(child.status) || WEXITSTATUS(child.status)) goto done;
  report(&(AirdbEvent){.kind=AIRDB_EXIT,.pid=pid});
  *error = NULL;
  result = 1;
done:
  airdb_cfi_close(cfi);
  trace_close(&child);
  elf_dbg_close(db);
  free(full_exe);
  return result;
}

/* ------------------------------------------------------------------------
 * Interactive GDB-like REPL (airdb repl / -i on run-elf & run-holyc)
 * ------------------------------------------------------------------------ */

enum { AIRDB_MAX_BPS = 64, AIRDB_REPL_LINE_CAP = 512 };

typedef struct {
  int active;
  uint32_t id;
  uint64_t addr;
  unsigned long original;
  char desc[128];
} AirdbBreakpoint;

typedef struct {
  TraceChild *child;
  int is_elf;
  ElfDbg *elf_db;
  AirdbCfi *cfi;
  uint64_t load_bias;
  JitMapTable *jit_maps;
  AirdbRegisters regs;
  int has_regs;
  AirdbBreakpoint bps[AIRDB_MAX_BPS];
  uint32_t next_bp_id;
  int running;
} ReplState;

static char *trim_ws(char *s) {
  while (*s && isspace((unsigned char)*s)) ++s;
  size_t n = strlen(s);
  while (n && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
  return s;
}

static int repl_refresh_regs(ReplState *st) {
  st->has_regs = trace_get_regs(st->child, &st->regs);
  return st->has_regs;
}

static void repl_symbolize_pc(const ReplState *st, uint64_t pc, AirdbFrame *out) {
  if (st->is_elf) symbolize_elf_pc(st->elf_db, st->load_bias, pc, out);
  else symbolize_jit_pc(st->jit_maps, pc, out);
}

static void repl_print_location(const ReplState *st) {
  if (!st->has_regs) {
    printf("stopped (pid %jd, registers unavailable on %s)\n",
           (intmax_t)st->child->pid, trace_backend_name());
    return;
  }
  AirdbFrame f;
  repl_symbolize_pc(st, st->regs.rip, &f);
  if (f.function && *f.function) {
    printf("0x%016" PRIx64 " in %s+%" PRIu32, st->regs.rip, f.function, f.function_offset);
    if (f.line) printf(" at %s:%" PRIu32, (f.source && *f.source) ? f.source : "<unknown>", f.line);
    putchar('\n');
  } else {
    printf("0x%016" PRIx64 " in <unsymbolized>\n", st->regs.rip);
  }
}

static int repl_parse_expr_addr(const ReplState *st, const char *expr, uint64_t *out) {
  if (!expr || !*expr || !out) return 0;
  if (expr[0] == '$') {
    if (!st->has_regs) return 0;
    size_t nregs = 0;
    const AirdbRegDesc *descs = airdb_arch_reg_descs(st->child->arch, &nregs);
    for (size_t i = 0; i < nregs; ++i) {
      if (!strcmp(expr + 1, descs[i].name)) {
        *out = airdb_read_reg_desc(&st->regs, &descs[i]);
        return 1;
      }
    }
    return 0;
  }
  char *end = NULL;
  unsigned long long v = strtoull(expr, &end, 0);
  if (end && !*end) { *out = (uint64_t)v; return 1; }
  if (st->is_elf) {
    const ElfDbgFunction *fn = elf_dbg_function(st->elf_db, expr);
    if (fn) { *out = st->load_bias + fn->addr; return 1; }
  } else if (st->jit_maps) {
    for (unsigned i = 0; i < st->jit_maps->count; ++i) {
      if (!strcmp(st->jit_maps->items[i].name, expr)) {
        *out = st->jit_maps->items[i].base;
        return 1;
      }
    }
  }
  return 0;
}

static int repl_add_bp(ReplState *st, const char *spec) {
  uint64_t addr = 0;
  char desc[128] = {0};
  const char *colon = strchr(spec, ':');
  if (spec[0] == '0' && (spec[1] == 'x' || spec[1] == 'X')) {
    if (!repl_parse_expr_addr(st, spec, &addr)) return 0;
    snprintf(desc, sizeof desc, "%s", spec);
  } else if (colon && st->is_elf) {
    char src[96];
    size_t slen = (size_t)(colon - spec);
    if (slen >= sizeof src) slen = sizeof src - 1;
    memcpy(src, spec, slen);
    src[slen] = '\0';
    uint32_t line = (uint32_t)strtoul(colon + 1, NULL, 10);
    if (!line) return 0;
    const char *cur_fn = "", *cur_src = "";
    uint32_t cur_line = 0, cur_off = 0;
    uint64_t static_addr = 0;
    if (st->has_regs && st->regs.rip >= st->load_bias &&
        elf_dbg_pc(st->elf_db, st->regs.rip - st->load_bias, &cur_fn, &cur_src, &cur_line, &cur_off) &&
        elf_dbg_exact_line(st->elf_db, src, cur_fn, line, &static_addr, &cur_off, &cur_src)) {
      addr = st->load_bias + static_addr;
      snprintf(desc, sizeof desc, "%s:%" PRIu32, src, line);
    } else {
      return 0;
    }
  } else if (isdigit((unsigned char)spec[0])) {
    uint32_t line = (uint32_t)strtoul(spec, NULL, 10);
    if (!line || !st->has_regs) return 0;
    AirdbFrame f;
    repl_symbolize_pc(st, st->regs.rip, &f);
    if (!f.function || !*f.function) return 0;
    if (st->is_elf) {
      uint64_t static_addr = 0;
      uint32_t off = 0;
      const char *src = "";
      if (!elf_dbg_exact_line(st->elf_db, f.source, f.function, line, &static_addr, &off, &src))
        return 0;
      addr = st->load_bias + static_addr;
    } else {
      const AirdbJitMap *m = find_jit_target(st->jit_maps, f.source, f.function);
      if (!m || !airdb_exact_line(m, line, &addr)) return 0;
    }
    snprintf(desc, sizeof desc, "%s:%" PRIu32, f.function, line);
  } else {
    if (st->is_elf) {
      const ElfDbgFunction *fn = elf_dbg_function(st->elf_db, spec);
      if (!fn) return 0;
      addr = st->load_bias + fn->addr;
      if (fn->first_line) {
        uint64_t la = 0;
        uint32_t loff = 0;
        const char *lsrc = "";
        if (elf_dbg_exact_line(st->elf_db, NULL, spec, fn->first_line, &la, &loff, &lsrc))
          addr = st->load_bias + la;
      }
      snprintf(desc, sizeof desc, "%s", spec);
    } else {
      for (unsigned i = 0; i < st->jit_maps->count; ++i) {
        if (!strcmp(st->jit_maps->items[i].name, spec)) {
          addr = st->jit_maps->items[i].base;
          snprintf(desc, sizeof desc, "%s", spec);
          break;
        }
      }
      if (!addr) return 0;
    }
  }
  int slot = -1;
  for (int i = 0; i < AIRDB_MAX_BPS; ++i) {
    if (st->bps[i].active && st->bps[i].addr == addr) {
      printf("Breakpoint %" PRIu32 " already at 0x%016" PRIx64 " (%s)\n",
             st->bps[i].id, addr, st->bps[i].desc);
      return 1;
    }
    if (!st->bps[i].active && slot < 0) slot = i;
  }
  if (slot < 0) { puts("airdb: breakpoint table full"); return 0; }
  unsigned long orig = 0;
  if (!trace_breakpoint(st->child, addr, &orig)) {
    printf("airdb: failed to insert breakpoint at 0x%016" PRIx64 "\n", addr);
    return 0;
  }
  st->bps[slot] = (AirdbBreakpoint){
    .active = 1,
    .id = ++st->next_bp_id,
    .addr = addr,
    .original = orig,
  };
  snprintf(st->bps[slot].desc, sizeof st->bps[slot].desc, "%s", desc);
  printf("Breakpoint %" PRIu32 " at 0x%016" PRIx64 " (%s)\n",
         st->bps[slot].id, addr, st->bps[slot].desc);
  return 1;
}

static void repl_delete_bp(ReplState *st, const char *arg) {
  if (!arg || !*arg) {
    for (int i = 0; i < AIRDB_MAX_BPS; ++i) {
      if (st->bps[i].active) {
        trace_restore(st->child, st->bps[i].addr, st->bps[i].original);
        st->bps[i].active = 0;
      }
    }
    puts("Deleted all breakpoints.");
    return;
  }
  uint32_t id = (uint32_t)strtoul(arg, NULL, 10);
  for (int i = 0; i < AIRDB_MAX_BPS; ++i) {
    if (st->bps[i].active && st->bps[i].id == id) {
      trace_restore(st->child, st->bps[i].addr, st->bps[i].original);
      st->bps[i].active = 0;
      printf("Deleted breakpoint %" PRIu32 ".\n", id);
      return;
    }
  }
  printf("No breakpoint numbered %" PRIu32 ".\n", id);
}

static AirdbBreakpoint *repl_find_bp_at(ReplState *st, uint64_t addr) {
  for (int i = 0; i < AIRDB_MAX_BPS; ++i)
    if (st->bps[i].active && st->bps[i].addr == addr) return &st->bps[i];
  return NULL;
}

static int repl_step_over_bp_if_needed(ReplState *st) {
  if (!st->has_regs) return 1;
  AirdbBreakpoint *bp = repl_find_bp_at(st, st->regs.rip);
  if (!bp) return 1;
  if (!trace_restore(st->child, bp->addr, bp->original)) return 0;
  if (!trace_instruction(st->child) || trace_wait(st->child) != SIGTRAP) return 0;
  trace_breakpoint(st->child, bp->addr, &bp->original);
  return 1;
}

static void repl_cmd_continue(ReplState *st) {
  if (!repl_step_over_bp_if_needed(st)) {
    puts("airdb: failed to step past breakpoint");
    st->running = 0;
    return;
  }
  if (!trace_continue(st->child)) {
    puts("airdb: continue failed");
    st->running = 0;
    return;
  }
  int sig = trace_wait(st->child);
  if (!st->is_elf && st->jit_maps) drain_jit_maps(st->child->socket, st->jit_maps);
  if (sig == 0) {
    if (WIFEXITED(st->child->status))
      printf("Process exited with status %d.\n", WEXITSTATUS(st->child->status));
    else if (WIFSIGNALED(st->child->status))
      printf("Process terminated by signal %d.\n", WTERMSIG(st->child->status));
    st->running = 0;
    return;
  }
  if (sig == SIGTRAP) {
    repl_refresh_regs(st);
    AirdbTrapInfo trap = airdb_arch_trap_info(st->child->arch);
    uint64_t hit_pc = st->has_regs && st->regs.rip >= trap.rewind_on_hit
                    ? st->regs.rip - trap.rewind_on_hit : 0;
    AirdbBreakpoint *bp = repl_find_bp_at(st, hit_pc);
    if (bp && trace_rewind_breakpoint(st->child, bp->addr, &st->regs)) {
      printf("Hit breakpoint %" PRIu32 " at ", bp->id);
      repl_print_location(st);
      return;
    }
    puts("Received SIGTRAP.");
    repl_print_location(st);
    return;
  }
  if (sig > 0) {
    repl_refresh_regs(st);
    printf("Process stopped on signal %d.\n", sig);
    repl_print_location(st);
    return;
  }
  puts("airdb: wait failed or timed out");
  st->running = 0;
}

static void repl_cmd_stepi(ReplState *st) {
  if (!repl_step_over_bp_if_needed(st)) {
    puts("airdb: stepi failed");
    return;
  }
  if (!trace_instruction(st->child)) { puts("airdb: single-step failed"); return; }
  int sig = trace_wait(st->child);
  if (!st->is_elf && st->jit_maps) drain_jit_maps(st->child->socket, st->jit_maps);
  if (sig == 0) { puts("Process exited."); st->running = 0; return; }
  uint64_t pc = 0;
  if (sig == SIGTRAP && trace_step_pc(st->child, &pc, &st->regs)) {
    st->has_regs = 1;
    repl_print_location(st);
  } else {
    repl_refresh_regs(st);
    printf("Stopped with signal %d.\n", sig);
    repl_print_location(st);
  }
}

static void repl_cmd_source_step(ReplState *st, int allow_leave) {
  if (!repl_refresh_regs(st)) { puts("airdb: registers unavailable"); return; }
  if (!repl_step_over_bp_if_needed(st)) { puts("airdb: failed to step past breakpoint"); return; }
  AirdbFrame start;
  repl_symbolize_pc(st, st->regs.rip, &start);
  uint32_t start_line = start.line;
  for (unsigned i = 0; i < 4096; ++i) {
    if (!trace_instruction(st->child)) { puts("airdb: step failed"); return; }
    int sig = trace_wait(st->child);
    if (!st->is_elf && st->jit_maps) drain_jit_maps(st->child->socket, st->jit_maps);
    if (sig == 0) { puts("Process exited."); st->running = 0; return; }
    if (sig != SIGTRAP) {
      repl_refresh_regs(st);
      printf("Stopped with signal %d.\n", sig);
      repl_print_location(st);
      return;
    }
    uint64_t pc = 0;
    if (!trace_step_pc(st->child, &pc, &st->regs)) break;
    st->has_regs = 1;
    AirdbFrame cur;
    repl_symbolize_pc(st, pc, &cur);
    if (cur.line && (cur.line != start_line ||
                     (allow_leave && start.function && cur.function && strcmp(cur.function, start.function)))) {
      repl_print_location(st);
      return;
    }
  }
  repl_print_location(st);
}

static void repl_cmd_regs(const ReplState *st) {
  if (!st->has_regs) { puts("Registers unavailable."); return; }
  size_t n = 0;
  const AirdbRegDesc *descs = airdb_arch_reg_descs(st->child->arch, &n);
  for (size_t i = 0; i < n; ++i) {
    printf("%-8s 0x%016" PRIx64 "%s",
           descs[i].name, airdb_read_reg_desc(&st->regs, &descs[i]),
           (i % 2 == 1 || i + 1 == n) ? "\n" : "  ");
  }
}

static void repl_cmd_bt(const ReplState *st) {
  if (!st->has_regs) { puts("Registers unavailable."); return; }
  AirdbFrame frames[AIRDB_MAX_BT_FRAMES];
  unsigned n = st->is_elf
             ? collect_backtrace_elf(st->child, &st->regs, st->elf_db, st->load_bias,
                                     st->cfi, frames)
             : collect_backtrace_jit(st->child, &st->regs, st->jit_maps, frames);
  for (unsigned i = 0; i < n; ++i) {
    printf("#%u  0x%016" PRIx64 " in %s+%" PRIu32,
           i, frames[i].pc,
           (frames[i].function && *frames[i].function) ? frames[i].function : "<unknown>",
           frames[i].function_offset);
    if (frames[i].line)
      printf(" (%s:%" PRIu32 ")", (frames[i].source && *frames[i].source) ? frames[i].source : "", frames[i].line);
    putchar('\n');
  }
  if (n == 1 && st->cfi && airdb_cfi_error(st->cfi))
    printf("note: could not unwind caller: %s\n", airdb_cfi_error(st->cfi));
}

#if defined(AIR_ENABLE_REFLECTION)
static void format_reflected_value(ReplState *st, const AirReflectRegistry *reg,
                                   const AirReflectTypeEntry *te, uint64_t addr,
                                   unsigned depth) {
  if (!te || depth > 3) { printf("<...>"); return; }
  uint8_t buf[16] = {0};
  size_t want = te->byte_size && te->byte_size <= sizeof buf ? te->byte_size : 8;
  switch (te->kind) {
    case AIR_REFLECT_STRUCT:
    case AIR_REFLECT_UNION: {
      printf("{");
      for (uint32_t i = 0; i < te->member_count && i < 16; ++i) {
        size_t midx = (size_t)te->first_member + i;
        if (midx >= reg->member_count) break;
        const AirReflectMember *m = &reg->members[midx];
        if (i) printf(", ");
        printf("%s=", (m->name && *m->name) ? m->name : "<anon>");
        const AirReflectTypeEntry *mt = air_reflect_find_type_by_id(reg, m->type_id);
        if (m->bit_width) {
          uint64_t raw = 0;
          size_t sz = m->byte_size && m->byte_size <= 8 ? m->byte_size : 8;
          if (trace_read_mem(st->child, addr + m->offset, &raw, sz) == sz) {
            uint64_t mask = m->bit_width >= 64 ? ~UINT64_C(0) : ((UINT64_C(1) << m->bit_width) - 1);
            uint64_t val = (raw >> m->bit_offset) & mask;
            printf("%" PRIu64, val);
          } else {
            printf("<unreadable>");
          }
        } else if (mt) {
          format_reflected_value(st, reg, mt, addr + m->offset, depth + 1);
        } else {
          printf("<type %u>", m->type_id);
        }
      }
      printf("}");
      return;
    }
    case AIR_REFLECT_POINTER:
      if (trace_read_mem(st->child, addr, buf, 8) == 8) {
        uint64_t ptr = 0;
        memcpy(&ptr, buf, 8);
        printf("0x%016" PRIx64, ptr);
      } else {
        printf("<unreadable>");
      }
      return;
    case AIR_REFLECT_FLOAT:
      if (te->byte_size == 4 && trace_read_mem(st->child, addr, buf, 4) == 4) {
        float fv = 0;
        memcpy(&fv, buf, 4);
        printf("%g", (double)fv);
        return;
      }
      if (te->byte_size == 8 && trace_read_mem(st->child, addr, buf, 8) == 8) {
        double dv = 0;
        memcpy(&dv, buf, 8);
        printf("%g", dv);
        return;
      }
      break;
    case AIR_REFLECT_BOOL:
      if (trace_read_mem(st->child, addr, buf, 1) == 1) {
        printf("%s", buf[0] ? "true" : "false");
        return;
      }
      break;
    case AIR_REFLECT_ENUM:
    case AIR_REFLECT_INTEGER:
      if (trace_read_mem(st->child, addr, buf, want) == want) {
        uint64_t uv = 0;
        memcpy(&uv, buf, want);
        if (te->flags & AIR_REFLECT_UNSIGNED)
          printf("%" PRIu64 " (0x%" PRIx64 ")", uv, uv);
        else {
          int64_t sv = 0;
          if (want == 1) sv = (int8_t)uv;
          else if (want == 2) sv = (int16_t)uv;
          else if (want == 4) sv = (int32_t)uv;
          else sv = (int64_t)uv;
          printf("%" PRId64 " (0x%" PRIx64 ")", sv, uv);
        }
        return;
      }
      break;
    default:
      break;
  }
  if (trace_read_mem(st->child, addr, buf, want) == want) {
    uint64_t v = 0;
    memcpy(&v, buf, want);
    printf("0x%" PRIx64, v);
  } else {
    printf("<unreadable>");
  }
}

#endif

static int repl_dwarf_reg(const ReplState *st, int dwarf_num, uint64_t *out) {
  size_t n = 0;
  const AirdbRegDesc *descs = airdb_arch_reg_descs(st->child->arch, &n);
  for (size_t i = 0; i < n; ++i) {
    if (descs[i].dwarf_num == dwarf_num) {
      *out = airdb_read_reg_desc(&st->regs, &descs[i]);
      return 1;
    }
  }
  return 0;
}

static int repl_cfa(ReplState *st, uint64_t *cfa) {
  if (!st->cfi || !st->has_regs) return 0;
  return airdb_cfi_cfa(st->cfi, st->regs.rip, &st->regs, cfa);
}

static void repl_print_local(ReplState *st, const AirReflectDebugLocal *v,
                             const ElfDbgLocalLoc *loc, const ElfDbgFunction *fn) {
#if defined(AIR_ENABLE_REFLECTION)
  const AirReflectRegistry *reg = st->is_elf ? elf_dbg_reflect(st->elf_db) : NULL;
  const AirReflectTypeEntry *te = (reg && v->type_name && *v->type_name)
                                ? air_reflect_find_type(reg, v->type_name) : NULL;
#endif
  printf("%s (%s) = ", v->name, (v->type_name && *v->type_name) ? v->type_name : "unknown");
  /* Location lists are PC-dependent: resolve them for this stop first. */
  ElfDbgLocalLoc resolved = {0};
  if (loc && st->is_elf && st->has_regs) {
    uint64_t pc = st->regs.rip >= st->load_bias ? st->regs.rip - st->load_bias : st->regs.rip;
    if (elf_dbg_local_at(st->elf_db, loc, pc, &resolved)) loc = &resolved;
  }
  uint64_t cfa = 0;
  int have_cfa = repl_cfa(st, &cfa);
  uint64_t addr = 0, reg_value = 0;
  int have_addr = 0, have_reg = 0;
  if (loc && st->has_regs) {
    switch (loc->kind) {
    case ELF_LOC_REGISTER:
      have_reg = repl_dwarf_reg(st, loc->reg, &reg_value);
      break;
    case ELF_LOC_BREG: {
      uint64_t base = 0;
      if (repl_dwarf_reg(st, loc->reg, &base)) {
        addr = base + (uint64_t)loc->offset;
        have_addr = 1;
      }
      break;
    }
    case ELF_LOC_CFA:
      if (have_cfa) { addr = cfa + (uint64_t)loc->offset; have_addr = 1; }
      break;
    case ELF_LOC_FBREG: {
      uint64_t base = 0;
      int have_base = 0;
      if (fn) {
        switch (fn->frame_base.kind) {
        case ELF_LOC_CFA:
          if (have_cfa) { base = cfa; have_base = 1; }
          break;
        case ELF_LOC_BREG: {
          uint64_t b = 0;
          if (repl_dwarf_reg(st, fn->frame_base.reg, &b)) {
            base = b + (uint64_t)fn->frame_base.offset;
            have_base = 1;
          }
          break;
        }
        case ELF_LOC_REGISTER:
          have_base = repl_dwarf_reg(st, fn->frame_base.reg, &base);
          break;
        default:
          break;
        }
      }
      /* DWARF default frame base is the CFA when DW_AT_frame_base is absent. */
      if (!have_base && have_cfa) { base = cfa; have_base = 1; }
      if (have_base) { addr = base + (uint64_t)loc->offset; have_addr = 1; }
      break;
    }
    default:
      break;
    }
  }
  if (!have_addr && !have_reg && st->has_regs) {
    if (v->legacy_offset != 0) {
      addr = st->regs.rbp + (uint64_t)(int64_t)v->legacy_offset;
      have_addr = 1;
    } else if (v->legacy_register > 0) {
      have_reg = repl_dwarf_reg(st, v->legacy_register, &reg_value);
    }
  }
  if (have_reg) {
    printf("%" PRId64 " (0x%016" PRIx64 ")\n", (int64_t)reg_value, reg_value);
    return;
  }
  if (have_addr) {
#if defined(AIR_ENABLE_REFLECTION)
    if (te) {
      format_reflected_value(st, reg, te, addr, 0);
      putchar('\n');
      return;
    }
#endif
    size_t width = loc && loc->size && loc->size <= 8 ? loc->size : 8;
    uint64_t val = 0;
    if (trace_read_mem(st->child, addr, &val, width) == width) {
      if (loc && loc->is_signed && width < 8 &&
          (val & (UINT64_C(1) << (width * 8 - 1))))
        val |= ~UINT64_C(0) << (width * 8);
      printf("%" PRId64 " (0x%016" PRIx64 ") [@0x%" PRIx64 "]\n",
             (int64_t)val, val, addr);
      return;
    }
  }
  printf("<location unavailable>\n");
}

#if defined(AIR_ENABLE_REFLECTION)
static int load_holyc_sidecar(const char *path, AirReflectRegistry *reg) {
  if (path[0] != '/') return 0;
  int fd = open(path,O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return 0;
  struct stat st;
  FILE *fp = NULL;
  uint8_t *buf = NULL;
  int ok = 0;
  if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 32*1024*1024)
    goto done;
  size_t size = (size_t)st.st_size;
  fp = fdopen(fd,"rb");
  if (!fp) goto done;
  buf = malloc(size);
  ok = buf && fread(buf,1,size,fp) == size && fgetc(fp) == EOF && !ferror(fp) &&
       air_reflect_decode_section(reg,buf,size) && reg->type_count;
done:
  free(buf);
  if (fp) fclose(fp); else close(fd);
  return ok;
}

static int holy_ptr(ReplState *st, const AirdbJitLocalMap *v, uint64_t *p) {
  static const int dwarf[16] = {0,2,1,3,7,6,4,5,8,9,10,11,12,13,14,15};
  if (v->x64_reg >= 0) return repl_dwarf_reg(st,dwarf[v->x64_reg],p);
  uint64_t base = st->regs.rbp;
  int64_t d = v->rbp_disp;
  if ((!base) || (d<0 && base<(uint64_t)-d) || (d>0 && base>UINT64_MAX-(uint64_t)d))
    return 0;
  uint64_t loc=base+(uint64_t)d;
  return loc<=UINT64_MAX-sizeof *p && trace_read_mem(st->child,loc,p,sizeof *p)==sizeof *p;
}

static void holy_print(ReplState *st, const AirdbJitLocalMap *v) {
  printf("%s (%s*) = ",v->name,v->record);
  if (!airdb_holyc_in_scope(v,st->regs.rip)) { puts("<location unavailable>"); return; }
  const AirReflectRegistry *r=st->jit_maps->registry;
  const AirReflectTypeEntry *t=airdb_holyc_layout(r,v);
  if (!t) { puts("<reflection layout mismatch>"); return; }
  uint64_t addr, live;
  if (!trace_read_u64(st->child,v->live_word,&live) || live != 1) {
    puts("<JIT function retired or unavailable>"); return;
  }
  if (!holy_ptr(st,v,&addr)) { puts("<location unavailable>"); return; }
  if (!addr) { puts("<null>"); return; }
  uint8_t bytes[AIRDB_JIT_RECORD_CAP];
  if (addr > UINT64_MAX - t->byte_size ||
      trace_read_mem(st->child,addr,bytes,t->byte_size) != t->byte_size) {
    puts("<unreadable>"); return;
  }
  if (!trace_read_u64(st->child,v->live_word,&live) || live != 1) {
    puts("<JIT function retired or unavailable>"); return;
  }
  putchar('{');
  for (unsigned i=0; i<t->member_count; ++i) {
    const AirReflectMember *m=&r->members[t->first_member+i];
    uint64_t word=0;
    for (unsigned j=0; j<m->byte_size; ++j)
      word |= (uint64_t)bytes[m->offset+j] << (8*j);
    printf("%s%s=",i ? ", " : "",m->name);
    if (m->flags & AIR_REFLECT_MEMBER_UNSIGNED) printf("%" PRIu64,word);
    else {
      unsigned bits=8*m->byte_size;
      uint64_t sign=UINT64_C(1)<<(bits-1);
      if (word & sign) printf("-%" PRIu64,(sign-1)-(word&(sign-1))+1);
      else printf("%" PRIu64,word);
    }
  }
  puts("}");
}

static void repl_holy_locals(ReplState *st, const char *filter) {
  JitMapTable *maps=st->jit_maps;
  int frame=-1;
  for (unsigned i=0; i<maps->count; ++i) {
    const AirdbJitMap *m=&maps->items[i];
    if (st->regs.rip < m->base || st->regs.rip-m->base >= m->size) continue;
    if (frame>=0) { puts("Ambiguous HolyC frame; no locals available."); return; }
    frame=(int)i;
  }
  if (frame<0) { puts("No enclosing HolyC JIT function."); return; }
  const struct HolyFrameLocals *l=&maps->records[frame];
  unsigned found=0;
  for (unsigned i=0;i<l->count;++i) {
    if (filter && strcmp(l->vars[i].name,filter)) continue;
    int unique=1;
    for (unsigned j=0;j<l->count;++j)
      if (j!=i && !strcmp(l->vars[i].name,l->vars[j].name)) unique=0;
    if (unique) { holy_print(st,&l->vars[i]); ++found; }
  }
  if (!found) printf("No reflected local recorded%s%s in %s.\n",filter?" for ":"",filter?filter:"",
                     maps->items[frame].name);
}
#endif

static void repl_cmd_locals(ReplState *st, const char *filter_name) {
#if defined(AIR_ENABLE_REFLECTION)
  if (!st->is_elf && st->has_regs && st->jit_maps && st->jit_maps->registry) {
    repl_holy_locals(st,filter_name);
    return;
  }
#endif
  if (!st->is_elf || !st->has_regs) {
    puts("No DWARF locals available at this stop.");
    return;
  }
  AirdbFrame f;
  repl_symbolize_pc(st, st->regs.rip, &f);
  if (!f.function || !*f.function) { puts("No enclosing function symbol."); return; }
  const ElfDbgFunction *fn = elf_dbg_function(st->elf_db, f.function);
  if (!fn || !fn->nlocals) {
    printf("No locals recorded for %s.\n", f.function);
    return;
  }
  int matched = 0;
  for (size_t i = 0; i < fn->nlocals; ++i) {
    if (filter_name && strcmp(fn->locals[i].name, filter_name) != 0) continue;
    repl_print_local(st, &fn->locals[i],
                      fn->local_locs ? &fn->local_locs[i] : NULL, fn);
    matched = 1;
  }
  if (filter_name && !matched)
    printf("No local '%s' in %s.\n", filter_name, f.function);
}

static void repl_cmd_examine(ReplState *st, const char *spec, const char *addr_str) {
  unsigned long count = 1;
  char fmt = 'x';
  char size_ch = 'g';
  if (spec && *spec == '/') {
    const char *p = spec + 1;
    if (isdigit((unsigned char)*p)) {
      char *end = NULL;
      count = strtoul(p, &end, 10);
      p = end;
    }
    while (*p) {
      if (*p == 'b' || *p == 'h' || *p == 'w' || *p == 'g') size_ch = *p;
      else fmt = *p;
      ++p;
    }
  }
  if (!count) count = 1;
  if (count > 256) count = 256;
  size_t elem_sz = size_ch == 'b' ? 1 : size_ch == 'h' ? 2 : size_ch == 'w' ? 4 : 8;
  uint64_t addr = 0;
  if (!repl_parse_expr_addr(st, addr_str, &addr)) {
    puts("Usage: x/<N><fmt> <addr|$reg|sym>");
    return;
  }
  size_t total = count * elem_sz;
  uint8_t *buf = malloc(total);
  if (!buf) return;
  size_t got = trace_read_mem(st->child, addr, buf, total);
  if (!got) {
    printf("Cannot read memory at 0x%016" PRIx64 "\n", addr);
    free(buf);
    return;
  }
  if (fmt == 's') {
    buf[got - 1] = '\0';
    printf("0x%016" PRIx64 ": \"%s\"\n", addr, (const char *)buf);
    free(buf);
    return;
  }
  size_t items = got / elem_sz;
  for (size_t i = 0; i < items; ++i) {
    if (i % (elem_sz == 1 ? 8 : elem_sz == 8 ? 2 : 4) == 0)
      printf("0x%016" PRIx64 ":", addr + i * elem_sz);
    uint64_t v = 0;
    memcpy(&v, buf + i * elem_sz, elem_sz);
    if (fmt == 'd') printf(" %" PRId64, (int64_t)v);
    else if (fmt == 'u') printf(" %" PRIu64, v);
    else printf(" 0x%0*" PRIx64, (int)(elem_sz * 2), v);
    if ((i + 1) % (elem_sz == 1 ? 8 : elem_sz == 8 ? 2 : 4) == 0 || i + 1 == items)
      putchar('\n');
  }
  free(buf);
}

static void repl_cmd_disasm(ReplState *st, const char *arg) {
  uint64_t start = 0;
  size_t len = 64;
  if (arg && *arg) {
    if (st->is_elf) {
      const ElfDbgFunction *fn = elf_dbg_function(st->elf_db, arg);
      if (fn) {
        start = st->load_bias + fn->addr;
        len = fn->size > 256 ? 256 : (size_t)fn->size;
      } else if (!repl_parse_expr_addr(st, arg, &start)) {
        printf("Unknown symbol or address: %s\n", arg);
        return;
      }
    } else if (!repl_parse_expr_addr(st, arg, &start)) {
      printf("Unknown symbol or address: %s\n", arg);
      return;
    }
  } else if (st->has_regs) {
    start = st->regs.rip;
  } else {
    puts("Registers unavailable.");
    return;
  }
  uint8_t buf[256];
  if (len > sizeof buf) len = sizeof buf;
  size_t got = trace_read_mem(st->child, start, buf, len);
  if (!got) { printf("Cannot read code at 0x%016" PRIx64 "\n", start); return; }
  for (size_t i = 0; i < got; i += 16) {
    printf("%s 0x%016" PRIx64 ":",
           (st->has_regs && st->regs.rip >= start + i && st->regs.rip < start + i + 16) ? "=>" : "  ",
           start + i);
    for (size_t j = 0; j < 16 && i + j < got; ++j)
      printf(" %02x", buf[i + j]);
    putchar('\n');
  }
}

static void repl_cmd_threads(ReplState *st) {
  pid_t tids[64];
  size_t n = trace_list_threads(st->child, tids, 64);
  for (size_t i = 0; i < n; ++i) {
    printf("%c %zu  Thread %jd\n",
           tids[i] == st->child->pid ? '*' : ' ',
           i + 1, (intmax_t)tids[i]);
  }
}

static void repl_help(void) {
  puts("airdb commands:\n"
       "  break|b <fn|line|file:line|0xaddr>  set software breakpoint\n"
       "  delete|d [id]                       delete breakpoint(s)\n"
       "  continue|c                          resume execution\n"
       "  step|s                              source step (into)\n"
       "  next|n                              source step (stay in function)\n"
       "  stepi|si                            single machine instruction\n"
       "  backtrace|bt                        frame-pointer stack trace\n"
#if defined(AIR_ENABLE_REFLECTION)
       "  locals|info locals                  print locals (DWARF + .air.reflect)\n"
#else
       "  locals|info locals                  print DWARF locals\n"
#endif
       "  regs|info registers                 dump integer registers\n"
       "  print|p <var|$reg|0xaddr>           print variable or register\n"
       "  x/<N><fmt> <addr|$reg|sym>          examine memory (b/h/w/g, x/d/u/s)\n"
       "  disasm|uf [fn|0xaddr]               dump instruction bytes\n"
       "  threads                             list process threads\n"
       "  help|h                              show this help\n"
       "  quit|q                              terminate inferior and exit");
}

static void repl_loop(ReplState *st) {
  char line[AIRDB_REPL_LINE_CAP];
  repl_print_location(st);
  while (st->running) {
    fputs("(airdb) ", stdout);
    fflush(stdout);
    if (!fgets(line, sizeof line, stdin)) break;
    char *cmd = trim_ws(line);
    if (!*cmd) continue;
    char *arg = cmd;
    while (*arg && !isspace((unsigned char)*arg)) ++arg;
    if (*arg) { *arg++ = '\0'; arg = trim_ws(arg); }

    if (!strcmp(cmd, "q") || !strcmp(cmd, "quit")) {
      break;
    } else if (!strcmp(cmd, "h") || !strcmp(cmd, "help")) {
      repl_help();
    } else if (!strcmp(cmd, "b") || !strcmp(cmd, "break")) {
      if (!*arg) puts("Usage: break <fn|line|file:line|0xaddr>");
      else if (!repl_add_bp(st, arg)) puts("airdb: unable to resolve breakpoint target");
    } else if (!strcmp(cmd, "d") || !strcmp(cmd, "delete")) {
      repl_delete_bp(st, arg);
    } else if (!strcmp(cmd, "c") || !strcmp(cmd, "continue")) {
      repl_cmd_continue(st);
    } else if (!strcmp(cmd, "si") || !strcmp(cmd, "stepi")) {
      repl_cmd_stepi(st);
    } else if (!strcmp(cmd, "s") || !strcmp(cmd, "step")) {
      repl_cmd_source_step(st, 1);
    } else if (!strcmp(cmd, "n") || !strcmp(cmd, "next")) {
      repl_cmd_source_step(st, 0);
    } else if (!strcmp(cmd, "bt") || !strcmp(cmd, "backtrace")) {
      repl_cmd_bt(st);
    } else if (!strcmp(cmd, "regs") || (!strcmp(cmd, "info") && (!strcmp(arg, "registers") || !strcmp(arg, "regs")))) {
      repl_cmd_regs(st);
    } else if (!strcmp(cmd, "locals") || (!strcmp(cmd, "info") && !strcmp(arg, "locals"))) {
      repl_cmd_locals(st, NULL);
    } else if (!strcmp(cmd, "p") || !strcmp(cmd, "print")) {
      if (!*arg) puts("Usage: print <var|$reg|0xaddr>");
      else if (arg[0] == '$' || (arg[0] == '0' && (arg[1] == 'x' || arg[1] == 'X'))) {
        uint64_t val = 0;
        if (repl_parse_expr_addr(st, arg, &val))
          printf("%s = %" PRId64 " (0x%016" PRIx64 ")\n", arg, (int64_t)val, val);
        else
          printf("Cannot evaluate '%s'\n", arg);
      } else {
        repl_cmd_locals(st, arg);
      }
    } else if (cmd[0] == 'x' && (cmd[1] == '/' || cmd[1] == '\0')) {
      repl_cmd_examine(st, cmd + 1, arg);
    } else if (!strcmp(cmd, "disasm") || !strcmp(cmd, "uf")) {
      repl_cmd_disasm(st, arg);
    } else if (!strcmp(cmd, "threads")) {
      repl_cmd_threads(st);
    } else {
      printf("Unknown command '%s'. Type 'help' for commands.\n", cmd);
    }
  }
}

int airdb_live_repl_elf(const char *exe, const char *source, const char *function, uint32_t line,
                        const char **error) {
  int result = 0;
  TraceChild child = {.socket = -1};
  ElfDbg *db = NULL;
  AirdbCfi *cfi = NULL;
  char *full_exe = realpath(exe, NULL);
  *error = "need local executable";
  if (!regular(full_exe) || access(full_exe, X_OK)) goto done;
  db = elf_dbg_open(full_exe, error);
  if (!db) goto done;
  if (!trace_spawn_elf(&child, full_exe, error)) goto done;
  /* Relax deadline during interactive sessions so the user can inspect state. */
  child.deadline = UINT64_MAX / 2;

  ElfDbgStats st_info = elf_dbg_stats(db);
  uint64_t load_bias = 0;
  if (st_info.elf_type == 3 && st_info.phdr_vaddr)
    trace_pie_load_bias(&child, st_info.phdr_vaddr, &load_bias);

  cfi = open_eh_cfi(db, load_bias);
  ReplState st = {
    .child = &child,
    .is_elf = 1,
    .elf_db = db,
    .cfi = cfi,
    .load_bias = load_bias,
    .running = 1,
  };
  repl_refresh_regs(&st);

  if (function && *function && line) {
    uint64_t static_bp = 0;
    uint32_t off = 0;
    const char *rsrc = "";
    if (elf_dbg_exact_line(db, source, function, line, &static_bp, &off, &rsrc)) {
      char spec[32];
      snprintf(spec, sizeof spec, "0x%" PRIx64, load_bias + static_bp);
      if (repl_add_bp(&st, spec))
        repl_cmd_continue(&st);
    }
  } else if (function && *function) {
    repl_add_bp(&st, function);
  }

  printf("airdb REPL (%s, %zu reflect types, %zu reflect funcs)\n",
         trace_backend_name(), st_info.reflect_types, st_info.reflect_funcs);
  if (st.running) repl_loop(&st);
  *error = NULL;
  result = 1;
done:
  airdb_cfi_close(cfi);
  trace_close(&child);
  elf_dbg_close(db);
  free(full_exe);
  return result;
}

int airdb_live_repl_holyc(const char *exe, const char *boot, const char *script,
                          const char *source, const char *function, uint32_t line,
                          const char **error) {
  int result = 0;
#if defined(AIR_ENABLE_REFLECTION)
  AirReflectRegistry registry = {0};
#endif
  TraceChild child = {.socket = -1};
  JitMapTable maps = {.items = calloc(AIRDB_MAX_JIT_MAPS, sizeof *maps.items)};
  char *full_exe = realpath(exe, NULL), *full_src = realpath(source, NULL), *full_boot = realpath(boot, NULL);
  *error = "out of memory";
  if (!maps.items) goto done;
  *error = "need local Aiwnios executable, boot directory, and HolyC source";
  if (!regular(full_exe) || access(full_exe, X_OK) || !regular(full_src) || !directory(full_boot) ||
      !function || !*function) goto done;

  const char *sidecar = getenv("AIRDB_HOLYC_REFLECTION");
  if (sidecar && *sidecar) {
#if defined(AIR_ENABLE_REFLECTION)
    *error = "cannot read valid HolyC reflection sidecar (absolute path required)";
    if (!load_holyc_sidecar(sidecar,&registry)) goto done;
    *error = "out of memory";
    maps.records = calloc(AIRDB_MAX_JIT_MAPS,sizeof *maps.records);
    if (!maps.records) goto done;
    maps.registry = &registry;
#else
    *error = "HolyC sidecar requires AIR_ENABLE_REFLECTION=ON";
    goto done;
#endif
  }
  if (!trace_spawn(&child, full_exe, full_boot, script, full_src, function, error)) goto done;
  child.deadline = UINT64_MAX / 2;
  *error = "Aiwnios did not publish the selected Tier-0 HolyC function";
  if (!trace_continue(&child) || trace_wait(&child) != SIGSTOP) goto done;
  drain_jit_maps(child.socket, &maps);

  ReplState st = {
    .child = &child,
    .is_elf = 0,
    .jit_maps = &maps,
    .running = 1,
  };
  repl_refresh_regs(&st);

  const AirdbJitMap *target = find_jit_target(&maps, full_src, function);
  if (target && line) {
    uint64_t bp = 0;
    if (airdb_exact_line(target, line, &bp)) {
      char spec[32];
      snprintf(spec, sizeof spec, "0x%" PRIx64, bp);
      if (repl_add_bp(&st, spec))
        repl_cmd_continue(&st);
    }
  } else if (target) {
    char spec[32];
    snprintf(spec, sizeof spec, "0x%" PRIx64, target->base);
    repl_add_bp(&st, spec);
  }

  printf("airdb HolyC REPL (%s, %u JIT map(s))\n", trace_backend_name(), maps.count);
  if (st.running) repl_loop(&st);
  *error = NULL;
  result = 1;
done:
  trace_close(&child);
#if defined(AIR_ENABLE_REFLECTION)
  free(maps.records);
  air_reflect_free(&registry);
#endif
  free(maps.items);
  free(full_exe); free(full_src); free(full_boot);
  return result;
}
