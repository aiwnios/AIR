#define _GNU_SOURCE
#include "live_process.h"
#include "jit_debug_wire.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

AirdbBackendKind trace_backend_kind(void) { return AIRDB_BACKEND_LINUX_PTRACE; }
const char *trace_backend_name(void) { return "linux-ptrace"; }

static uint64_t ticks(void) {
  struct timespec t;
  if (clock_gettime(CLOCK_MONOTONIC,&t)) return 0;
  return (uint64_t)t.tv_sec*1000 + (uint64_t)t.tv_nsec/1000000;
}
int trace_wait(TraceChild *p) {
  const struct timespec period = {.tv_nsec=1000000};
  while (p->pid > 0) {
    pid_t n = waitpid(p->pid,&p->status,WNOHANG);
    if (n > 0) {
      if (WIFSTOPPED(p->status)) return WSTOPSIG(p->status);
      if (WIFEXITED(p->status) || WIFSIGNALED(p->status)) { p->pid = 0; return 0; }
    } else if (n == -1 && errno != EINTR) return -1;
    uint64_t ms = ticks();
    if (!ms || ms >= p->deadline) { errno = ETIMEDOUT; return -1; }
    nanosleep(&period,NULL);
  }
  return -1;
}
void trace_close(TraceChild *p) {
  if (p->pid > 0) {
    kill(p->pid,SIGKILL);
    for (;;) {
      int status;
      if (waitpid(p->pid,&status,0) < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (WIFEXITED(status) || WIFSIGNALED(status)) break;
    }
    p->pid = 0;
  }
  if (p->socket >= 0) { close(p->socket); p->socket = -1; }
}
static void inferior(int fd, pid_t parent, const char *exe, const char *boot,
                     const char *script, const char *source, const char *function) {
  if (prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid() != parent) _exit(125);
  char number[32];
  snprintf(number,sizeof number,"%d",fd);
  if (fcntl(fd,F_SETFD,0) || chdir(boot) || dup2(STDERR_FILENO,STDOUT_FILENO) < 0 ||
      setenv("AIWN_JIT_DEBUG_SOURCE",source,1) || setenv("AIWN_AIRDB_JIT_FUNCTION",function,1) ||
      setenv("AIWN_AIRDB_JIT_FD",number,1) || setenv("AIWN_AIR_SCHED","0",1) ||
      setenv("AIWN_TIERED_JIT","0",1) || ptrace(PTRACE_TRACEME,0,NULL,NULL) < 0 || raise(SIGSTOP))
    _exit(125);
  execl(exe,exe,"--jit-opt-level=none","-dFc","-t",boot,script,(char *)NULL);
  _exit(126);
}
int trace_spawn(TraceChild *p, const char *exe, const char *boot, const char *script,
                const char *source, const char *function, const char **error) {
  *p = (TraceChild){.socket=-1,.arch=AIRDB_HOST_ARCH};
  uint64_t now = ticks();
  if (!now) { *error = "cannot obtain monotonic debugger clock"; return 0; }
  p->deadline = now + 20000;
  int pair[2];
  if (socketpair(AF_UNIX,SOCK_SEQPACKET | SOCK_CLOEXEC,0,pair)) {
    *error = "cannot open debugger child channel";
    return 0;
  }
  for (unsigned i = 0; i < 2; ++i) {
    if (pair[i] > STDERR_FILENO) continue;
    int fd = fcntl(pair[i],F_DUPFD_CLOEXEC,STDERR_FILENO+1);
    if (fd < 0) {
      close(pair[0]); close(pair[1]);
      *error = "cannot reserve the debugger child descriptor";
      return 0;
    }
    close(pair[i]); pair[i] = fd;
  }
  const pid_t parent = getpid();
  pid_t child = fork();
  if (child < 0) {
    close(pair[0]); close(pair[1]);
    *error = "cannot fork Aiwnios debugger child";
    return 0;
  }
  if (child == 0) {
    close(pair[0]);
    inferior(pair[1],parent,exe,boot,script,source,function);
  }
  close(pair[1]); p->socket = pair[0]; p->pid = child;
  uint32_t request = AIRDB_JIT_WIRE_REQUEST;
  if (trace_wait(p) != SIGSTOP ||
      ptrace(PTRACE_SETOPTIONS,p->pid,NULL,(void *)(uintptr_t)(PTRACE_O_EXITKILL|PTRACE_O_TRACEEXEC)) < 0 ||
      !trace_continue(p) || trace_wait(p) != SIGTRAP || (p->status >> 16) != PTRACE_EVENT_EXEC ||
      send(p->socket,&request,sizeof request,MSG_NOSIGNAL | MSG_DONTWAIT) != sizeof request) {
    *error = "cannot start traced Aiwnios child (exec failed or ptrace unavailable)";
    trace_close(p);
    return 0;
  }
  return 1;
}
int trace_spawn_elf(TraceChild *p, const char *exe, const char **error) {
  *p = (TraceChild){.socket=-1,.arch=AIRDB_HOST_ARCH};
  uint64_t now = ticks();
  if (!now) { *error = "cannot obtain monotonic debugger clock"; return 0; }
  p->deadline = now + 20000;
  const pid_t parent = getpid();
  pid_t child = fork();
  if (child < 0) {
    *error = "cannot fork ELF debugger child";
    return 0;
  }
  if (child == 0) {
    if (prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid() != parent) _exit(125);
    /* Redirect inferior stdout to stderr so airdb's JSONL event stream on stdout stays uncorrupted. */
    if (dup2(STDERR_FILENO,STDOUT_FILENO) < 0 ||
        ptrace(PTRACE_TRACEME,0,NULL,NULL) < 0 || raise(SIGSTOP))
      _exit(125);
    execl(exe,exe,(char *)NULL);
    _exit(126);
  }
  p->pid = child;
  if (trace_wait(p) != SIGSTOP ||
      ptrace(PTRACE_SETOPTIONS,p->pid,NULL,(void *)(uintptr_t)(PTRACE_O_EXITKILL|PTRACE_O_TRACEEXEC)) < 0 ||
      !trace_continue(p) || trace_wait(p) != SIGTRAP || (p->status >> 16) != PTRACE_EVENT_EXEC) {
    *error = "cannot start traced ELF child (exec failed or ptrace unavailable)";
    trace_close(p);
    return 0;
  }
  return 1;
}
int trace_pie_load_bias(TraceChild *p, uint64_t phdr_vaddr, uint64_t *out_bias) {
  /* Why AT_PHDR instead of parsing /proc/pid/maps: AT_PHDR is populated by the
   * kernel at exec time before user code runs and gives the exact runtime
   * address of the executable's program headers regardless of ASLR or path
   * aliases. Subtracting the static PT_PHDR vaddr yields the exact PIE slide. */
  char path[64];
  snprintf(path,sizeof path,"/proc/%jd/auxv",(intmax_t)p->pid);
  int fd = open(path,O_RDONLY);
  if (fd < 0) return 0;
  uint64_t pair[2];
  int found = 0;
  while (read(fd,pair,sizeof pair) == (ssize_t)sizeof pair) {
    if (pair[0] == 0) break;
    if (pair[0] == 3 /* AT_PHDR */) {
      if (pair[1] < phdr_vaddr) { close(fd); return 0; }
      *out_bias = pair[1] - phdr_vaddr;
      found = 1;
      break;
    }
  }
  close(fd);
  return found;
}
int trace_continue(TraceChild *p) {
  return p->pid > 0 && ptrace(PTRACE_CONT,p->pid,NULL,NULL) >= 0;
}
int trace_instruction(TraceChild *p) {
  return p->pid > 0 && ptrace(PTRACE_SINGLESTEP,p->pid,NULL,NULL) >= 0;
}
static int trap_kind(TraceChild *p, int breakpoint) {
  siginfo_t info;
  if (p->pid <= 0 || (p->status >> 16) != 0 ||
      ptrace(PTRACE_GETSIGINFO,p->pid,NULL,&info) < 0 || info.si_signo != SIGTRAP) return 0;
  // Linux reports the software INT3 as SI_KERNEL on some x86 kernels.
  return breakpoint ? info.si_code == TRAP_BRKPT || info.si_code == SI_KERNEL
                    : info.si_code == TRAP_TRACE;
}

#if defined(__x86_64__)
static void capture_registers(AirdbRegisters *out, const struct user_regs_struct *r) {
  if (!out) return;
  *out = (AirdbRegisters){
    .rip=r->rip,.rsp=r->rsp,.rbp=r->rbp,.rflags=r->eflags,
    .rax=r->rax,.rbx=r->rbx,.rcx=r->rcx,.rdx=r->rdx,.rsi=r->rsi,.rdi=r->rdi,
    .r8=r->r8,.r9=r->r9,.r10=r->r10,.r11=r->r11,.r12=r->r12,.r13=r->r13,.r14=r->r14,.r15=r->r15
  };
}
int trace_get_regs(TraceChild *p, AirdbRegisters *out) {
  struct user_regs_struct regs;
  if (p->pid <= 0 || !out || ptrace(PTRACE_GETREGS,p->pid,NULL,&regs) < 0) return 0;
  capture_registers(out,&regs);
  return 1;
}
int trace_step_pc(TraceChild *p, uint64_t *pc, AirdbRegisters *snapshot) {
  struct user_regs_struct regs;
  if (!trap_kind(p,0) || ptrace(PTRACE_GETREGS,p->pid,NULL,&regs) < 0) return 0;
  *pc = regs.rip;
  capture_registers(snapshot,&regs);
  return 1;
}
int trace_rewind_breakpoint(TraceChild *p, uint64_t pc, AirdbRegisters *snapshot) {
  struct user_regs_struct regs;
  AirdbTrapInfo trap = airdb_arch_trap_info(AIRDB_ARCH_X86_64);
  if (!trap_kind(p,1) || ptrace(PTRACE_GETREGS,p->pid,NULL,&regs) < 0 ||
      regs.rip != pc + trap.rewind_on_hit) return 0;
  regs.rip = pc;
  if (ptrace(PTRACE_SETREGS,p->pid,NULL,&regs) < 0) return 0;
  capture_registers(snapshot,&regs);
  return 1;
}
#else
/* Non-x86_64 Linux register hooks (AArch64 / RV64 / s390x) use the
 * PTRACE_GETREGSET/SETREGSET NT_PRSTATUS regset.  Each architecture exposes a
 * different user register structure, so capture only the generic slots that
 * airdb_arch_reg_descs() reads: PC -> rip, SP -> rsp, FP -> rbp, flags.
 * The kernel fills exactly sizeof(struct user_regs/struct user_pt_regs). */
#include <sys/uio.h>
#include <linux/elf.h> /* NT_PRSTATUS */
#if defined(__riscv) || defined(__s390x__)
#include <asm/ptrace.h> /* struct user_regs_struct */
#endif

static int getregset(TraceChild *p, void *buf, size_t len) {
  struct iovec io = {.iov_base = buf, .iov_len = len};
  if (p->pid <= 0 || !buf) return 0;
  if (ptrace(PTRACE_GETREGSET, p->pid, (void *)(uintptr_t)NT_PRSTATUS, &io) < 0) return 0;
  return io.iov_len == len;
}
#if defined(__s390x__)
static int setregset(TraceChild *p, const void *buf, size_t len) {
  struct iovec io = {.iov_base = (void *)buf, .iov_len = len};
  if (p->pid <= 0 || !buf) return 0;
  return ptrace(PTRACE_SETREGSET, p->pid, (void *)(uintptr_t)NT_PRSTATUS, &io) >= 0;
}
#endif

#if defined(__aarch64__)
/* Kernel UAPI layout of struct user_pt_regs (<asm/ptrace.h>). */
typedef struct {
  uint64_t regs[31];
  uint64_t sp;
  uint64_t pc;
  uint64_t pstate;
} AirdbAarch64Regs;
static void capture_registers(AirdbRegisters *out, const AirdbAarch64Regs *r) {
  if (!out) return;
  *out = (AirdbRegisters){
    .rip = r->pc, .rsp = r->sp, .rbp = r->regs[29], .rflags = r->pstate,
  };
}
int trace_get_regs(TraceChild *p, AirdbRegisters *out) {
  AirdbAarch64Regs regs;
  if (!out || !getregset(p, &regs, sizeof regs)) return 0;
  capture_registers(out, &regs);
  return 1;
}
int trace_rewind_breakpoint(TraceChild *p, uint64_t pc, AirdbRegisters *snapshot) {
  AirdbRegisters regs;
  AirdbTrapInfo trap = airdb_arch_trap_info(AIRDB_ARCH_AARCH64);
  if (!trap_kind(p, 1) || !trace_get_regs(p, &regs)) return 0;
  if (regs.rip != pc + trap.rewind_on_hit) return 0;
  if (snapshot) *snapshot = regs;
  return 1;
}

#elif defined(__riscv) && (__riscv_xlen == 64)
/* struct user_regs_struct comes from <asm/ptrace.h> on RISC-V (already
 * included through <sys/ptrace.h> on this toolchain). */
static void capture_registers(AirdbRegisters *out, const struct user_regs_struct *r) {
  if (!out) return;
  *out = (AirdbRegisters){
    .rip = r->pc, .rsp = r->sp, .rbp = r->s0,
    .rax = r->a0, .rbx = r->a1, .rcx = r->a2, .rdx = r->a3,
    .rsi = r->a4, .rdi = r->a5, .r8 = r->a6, .r9 = r->a7,
    .r10 = r->t0, .r11 = r->t1, .r12 = r->t2, .r13 = r->s1,
    .r14 = r->s2, .r15 = r->ra,
  };
}
int trace_get_regs(TraceChild *p, AirdbRegisters *out) {
  struct user_regs_struct regs;
  if (!out || !getregset(p, &regs, sizeof regs)) return 0;
  capture_registers(out, &regs);
  return 1;
}
int trace_rewind_breakpoint(TraceChild *p, uint64_t pc, AirdbRegisters *snapshot) {
  AirdbRegisters regs;
  AirdbTrapInfo trap = airdb_arch_trap_info(AIRDB_ARCH_RV64);
  if (!trap_kind(p, 1) || !trace_get_regs(p, &regs)) return 0;
  if (regs.rip != pc + trap.rewind_on_hit) return 0;
  if (snapshot) *snapshot = regs;
  return 1;
}

#elif defined(__s390x__)
static void capture_registers(AirdbRegisters *out, const struct user_regs_struct *r) {
  if (!out) return;
  *out = (AirdbRegisters){
    .rip = r->psw.addr, .rflags = r->psw.mask,
    .rsp = r->gprs[15], .rbp = r->gprs[11],
    .rax = r->gprs[2], .rdx = r->gprs[1], .rcx = r->gprs[0],
    .rsi = r->gprs[3], .rdi = r->gprs[2],
    .r8 = r->gprs[8], .r9 = r->gprs[9], .r10 = r->gprs[10],
    .r12 = r->gprs[12], .r13 = r->gprs[13], .r14 = r->gprs[14],
  };
}
int trace_get_regs(TraceChild *p, AirdbRegisters *out) {
  struct user_regs_struct regs;
  if (!out || !getregset(p, &regs, sizeof regs)) return 0;
  capture_registers(out, &regs);
  return 1;
}
int trace_rewind_breakpoint(TraceChild *p, uint64_t pc, AirdbRegisters *snapshot) {
  struct user_regs_struct regs;
  AirdbTrapInfo trap = airdb_arch_trap_info(AIRDB_ARCH_S390X);
  if (!trap_kind(p, 1) || !getregset(p, &regs, sizeof regs)) return 0;
  if (regs.psw.addr != pc + trap.rewind_on_hit) return 0;
  regs.psw.addr = pc;
  if (!setregset(p, &regs, sizeof regs)) return 0;
  AirdbRegisters reg_out;
  capture_registers(&reg_out, &regs);
  if (snapshot) *snapshot = reg_out;
  return 1;
}

#else
int trace_get_regs(TraceChild *p, AirdbRegisters *out) {
  (void)p; (void)out;
  return 0;
}
int trace_rewind_breakpoint(TraceChild *p, uint64_t pc, AirdbRegisters *snapshot) {
  (void)p; (void)pc; (void)snapshot;
  return 0;
}
#endif

int trace_step_pc(TraceChild *p, uint64_t *pc, AirdbRegisters *snapshot) {
  AirdbRegisters regs;
  if (!trap_kind(p, 0) || !trace_get_regs(p, &regs)) return 0;
  if (pc) *pc = regs.rip;
  if (snapshot) *snapshot = regs;
  return 1;
}
#endif

static void *word_at(uint64_t pc) { return (void *)(uintptr_t)(pc & ~(uint64_t)(sizeof(long)-1)); }
int trace_breakpoint(TraceChild *p, uint64_t pc, unsigned long *original) {
  if (p->pid <= 0) return 0;
  AirdbTrapInfo trap_info = airdb_arch_trap_info(p->arch != AIRDB_ARCH_UNKNOWN ? p->arch : AIRDB_HOST_ARCH);
  if (!trap_info.size || trap_info.size > sizeof(long)) return 0;
  unsigned shift = (unsigned)(pc & (sizeof(long)-1)) * 8u;
  if (shift + (unsigned)trap_info.size * 8u > (unsigned)sizeof(long) * 8u) return 0;
  errno = 0;
  long old = ptrace(PTRACE_PEEKTEXT,p->pid,word_at(pc),NULL);
  if (old == -1 && errno) return 0;
  *original = (unsigned long)old;
  unsigned long mask = 0;
  unsigned long trap_bits = 0;
  for (unsigned i = 0; i < trap_info.size; ++i) {
    mask |= 0xfful << (i * 8u);
    trap_bits |= (unsigned long)trap_info.bytes[i] << (i * 8u);
  }
  if (((*original >> shift) & mask) == trap_bits) return 0;
  unsigned long patched = (*original & ~(mask << shift)) | (trap_bits << shift);
  return ptrace(PTRACE_POKETEXT,p->pid,word_at(pc),(void *)(uintptr_t)patched) >= 0;
}
int trace_restore(TraceChild *p, uint64_t pc, unsigned long original) {
  return p->pid > 0 && ptrace(PTRACE_POKETEXT,p->pid,word_at(pc),(void *)(uintptr_t)original) >= 0;
}
int trace_read_u64(TraceChild *p, uint64_t addr, uint64_t *out) {
  if (p->pid <= 0 || (addr & 7u) != 0) return 0;
  errno = 0;
  long word = ptrace(PTRACE_PEEKDATA,p->pid,(void *)(uintptr_t)addr,NULL);
  if (word == -1 && errno) return 0;
  *out = (uint64_t)(unsigned long)word;
  return 1;
}
size_t trace_read_mem(TraceChild *p, uint64_t addr, void *buf, size_t len) {
  if (p->pid <= 0 || !buf || !len) return 0;
  uint8_t *out = buf;
  size_t done = 0;
  while (done < len) {
    uint64_t cur = addr + done;
    uint64_t aligned = cur & ~(uint64_t)(sizeof(long) - 1);
    size_t off = (size_t)(cur - aligned);
    errno = 0;
    long word = ptrace(PTRACE_PEEKDATA, p->pid, (void *)(uintptr_t)aligned, NULL);
    if (word == -1 && errno) break;
    uint8_t bytes[sizeof(long)];
    memcpy(bytes, &word, sizeof(long));
    size_t take = sizeof(long) - off;
    if (take > len - done) take = len - done;
    memcpy(out + done, bytes + off, take);
    done += take;
  }
  return done;
}
size_t trace_list_threads(TraceChild *p, pid_t *tids, size_t max_tids) {
  if (p->pid <= 0 || !tids || !max_tids) return 0;
  char path[64];
  snprintf(path, sizeof path, "/proc/%jd/task", (intmax_t)p->pid);
  DIR *d = opendir(path);
  if (!d) {
    tids[0] = p->pid;
    return 1;
  }
  size_t n = 0;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL && n < max_tids) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
    char *end = NULL;
    long tid = strtol(ent->d_name, &end, 10);
    if (end && !*end && tid > 0) tids[n++] = (pid_t)tid;
  }
  closedir(d);
  return n ? n : ((tids[0] = p->pid), 1u);
}

#else
/* Cross-platform backend dispatch stubs for macOS (Mach), BSD (ptrace), and
 * Win32 (DebugActiveProcess/ContinueDebugEvent). */
#if defined(__APPLE__)
AirdbBackendKind trace_backend_kind(void) { return AIRDB_BACKEND_MACOS_MACH; }
const char *trace_backend_name(void) { return "macos-mach-stub"; }
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
AirdbBackendKind trace_backend_kind(void) { return AIRDB_BACKEND_BSD_PTRACE; }
const char *trace_backend_name(void) { return "bsd-ptrace-stub"; }
#elif defined(_WIN32)
AirdbBackendKind trace_backend_kind(void) { return AIRDB_BACKEND_WIN32_DEBUG; }
const char *trace_backend_name(void) { return "win32-debug-stub"; }
#else
AirdbBackendKind trace_backend_kind(void) { return AIRDB_BACKEND_UNSUPPORTED; }
const char *trace_backend_name(void) { return "unsupported"; }
#endif

int trace_wait(TraceChild *p) { (void)p; return -1; }
void trace_close(TraceChild *p) { if (p) { p->pid = 0; p->socket = -1; } }
int trace_spawn(TraceChild *p, const char *exe, const char *boot, const char *script,
                const char *source, const char *function, const char **error) {
  (void)p; (void)exe; (void)boot; (void)script; (void)source; (void)function;
  if (error) *error = "live tracing backend not yet implemented on this OS";
  return 0;
}
int trace_spawn_elf(TraceChild *p, const char *exe, const char **error) {
  (void)p; (void)exe;
  if (error) *error = "live tracing backend not yet implemented on this OS";
  return 0;
}
int trace_pie_load_bias(TraceChild *p, uint64_t phdr_vaddr, uint64_t *out_bias) {
  (void)p; (void)phdr_vaddr; (void)out_bias;
  return 0;
}
int trace_continue(TraceChild *p) { (void)p; return 0; }
int trace_instruction(TraceChild *p) { (void)p; return 0; }
int trace_get_regs(TraceChild *p, AirdbRegisters *out) { (void)p; (void)out; return 0; }
int trace_step_pc(TraceChild *p, uint64_t *pc, AirdbRegisters *snapshot) {
  (void)p; (void)pc; (void)snapshot; return 0;
}
int trace_rewind_breakpoint(TraceChild *p, uint64_t pc, AirdbRegisters *snapshot) {
  (void)p; (void)pc; (void)snapshot; return 0;
}
int trace_breakpoint(TraceChild *p, uint64_t pc, unsigned long *original) {
  (void)p; (void)pc; (void)original; return 0;
}
int trace_restore(TraceChild *p, uint64_t pc, unsigned long original) {
  (void)p; (void)pc; (void)original; return 0;
}
int trace_read_u64(TraceChild *p, uint64_t addr, uint64_t *out) {
  (void)p; (void)addr; (void)out; return 0;
}
size_t trace_read_mem(TraceChild *p, uint64_t addr, void *buf, size_t len) {
  (void)p; (void)addr; (void)buf; (void)len; return 0;
}
size_t trace_list_threads(TraceChild *p, pid_t *tids, size_t max_tids) {
  (void)p; (void)tids; (void)max_tids; return 0;
}
#endif
