/* Offline HCRT/ELF debug reader and opt-in launched-child debugger. */
#include "elf_debug.h"
#include "hcrt.h"
#if defined(AIWN_EXPERIMENTAL_AIRDB_RUN)
#include "live_run.h"
#endif

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

static int usage(FILE *out) {
  fputs("Usage: airdb hcrt <HCRT2.BIN> <HCRT2.DBG.Z> <command>\n"
        "  stats                      counts and archive sizes\n"
        "  function NAME              symbol, source range, and declarations\n"
        "  line NAME LINE             exact legacy source row (decimal)\n"
        "  offset NAME OFFSET         nearest source row for a function byte offset\n"
        "  pc OFFSET                  nearest source row for a module byte offset\n"
        "       airdb elf <executable> <command>\n"
        "  stats                      ELF symbol and DWARF line counts\n"
        "  function NAME              symbol address, extent, and source range\n"
        "  line NAME LINE             exact DWARF source row (decimal)\n"
        "  pc ADDR                    symbol and source row for a static virtual address\n"
        "  locals NAME                DWARF local declarations of a function\n"
        "Offsets use decimal or a 0x prefix. Results are JSON.\n",out);
#if defined(AIWN_EXPERIMENTAL_AIRDB_RUN)
  fputs("       airdb run-holyc <aiwnios> <boot-dir> <script.HC> <source.HC> <function> <line> [--registers] [--backtrace] [-i]\n"
        "       airdb run-elf <executable> <source> <function> <line> [--registers] [--backtrace] [-i]\n"
        "       airdb repl elf <executable> [function] [line]\n"
        "       airdb repl holyc <aiwnios> <boot-dir> <script.HC> <source.HC> <function> [line]\n",out);
#endif
  return out == stdout ? 0 : 2;
}
static int number(const char *arg, int decimal, uint32_t *value) {
  if (arg[0] < '0' || arg[0] > '9') return 0;
  int base = !decimal && arg[0] == '0' && (arg[1]=='x' || arg[1]=='X') ? 16 : 10;
  char *end;
  errno = 0;
  unsigned long long parsed = strtoull(arg,&end,base);
  if (errno || *end || parsed > UINT32_MAX) return 0;
  *value = (uint32_t)parsed;
  return 1;
}
static int number64(const char *arg, uint64_t *value) {
  if (arg[0] < '0' || arg[0] > '9') return 0;
  int base = arg[0] == '0' && (arg[1]=='x' || arg[1]=='X') ? 16 : 10;
  char *end;
  errno = 0;
  unsigned long long parsed = strtoull(arg,&end,base);
  if (errno || *end) return 0;
  *value = (uint64_t)parsed;
  return 1;
}
static void json_string(const char *s) {
  putchar('"');
  for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
    unsigned c = *p;
    if (c == '"' || c == '\\') { putchar('\\'); putchar((int)c); }
    else if (c < 0x20 || c >= 0x7f) printf("\\u%04x",c);
    else putchar((int)c);
  }
  putchar('"');
}
static void common(const HcrtFunction *f) {
  fputs("{\"function\":",stdout); json_string(f->name);
  fputs(",\"source\":",stdout); json_string(f->source);
}
static void describe(const HcrtFunction *f) {
  common(f);
  printf(",\"module_pc\":%" PRIu32 ",\"extent\":%" PRIu32
         ",\"first_line\":%" PRIu32 ",\"last_line\":%" PRIu32
         ",\"mapped_lines\":%" PRIu32 ",\"frame_size\":%" PRIu32 ",\"help\":",
         f->module_pc,f->extent,f->first_line,f->last_line,f->mapped_lines,f->frame_size);
  json_string(f->help);
  fputs(",\"declarations\":[",stdout);
  HcrtLocals it = hcrt_locals(f);
  HcrtLocal v;
  unsigned n = 0;
  while (hcrt_next_local(&it,&v)) {
    if (n++) putchar(',');
    fputs("{\"name\":",stdout); json_string(v.name);
    fputs(",\"type\":",stdout);
    if (*v.type) json_string(v.type);
    else fputs("null",stdout);
    printf(",\"legacy_register\":%" PRId32 ",\"legacy_offset\":%" PRId32
           ",\"pointer_stars\":%" PRIu32 ",\"total_elements\":%" PRIu32 "}",
           v.legacy_register,v.legacy_offset,v.pointer_stars,v.total_elements);
  }
  puts("]}");
}

#if defined(AIWN_EXPERIMENTAL_AIRDB_RUN)
static void report_registers(const AirdbRegisters *r) {
  /* JSON numbers cannot round-trip arbitrary x64 registers in all clients. */
#define ADB_REG(field) ",\"" #field "\":\"0x%016" PRIx64 "\""
  printf(",\"registers\":{\"rip\":\"0x%016" PRIx64 "\""
         ADB_REG(rsp) ADB_REG(rbp) ADB_REG(rflags)
         ADB_REG(rax) ADB_REG(rbx) ADB_REG(rcx) ADB_REG(rdx) ADB_REG(rsi) ADB_REG(rdi)
         ADB_REG(r8) ADB_REG(r9) ADB_REG(r10) ADB_REG(r11) ADB_REG(r12)
         ADB_REG(r13) ADB_REG(r14) ADB_REG(r15) "}",
         r->rip,r->rsp,r->rbp,r->rflags,r->rax,r->rbx,r->rcx,r->rdx,r->rsi,r->rdi,
         r->r8,r->r9,r->r10,r->r11,r->r12,r->r13,r->r14,r->r15);
#undef ADB_REG
}
static void report_backtrace(const AirdbFrame *frames, unsigned count) {
  fputs(",\"backtrace\":[",stdout);
  for (unsigned i = 0; i < count; ++i) {
    if (i) putchar(',');
    printf("{\"pc\":\"0x%016" PRIx64 "\",\"function\":",frames[i].pc);
    json_string(frames[i].function ? frames[i].function : "");
    fputs(",\"source\":",stdout);
    json_string(frames[i].source ? frames[i].source : "");
    printf(",\"line\":%" PRIu32 ",\"function_offset\":%" PRIu32 "}",
           frames[i].line,frames[i].function_offset);
  }
  putchar(']');
}
static void report(const AirdbEvent *e) {
  static const char *const names[] = {"launch","breakpoint","step","exit"};
  printf("{\"event\":\"%s\",\"pid\":%jd",names[e->kind],(intmax_t)e->pid);
  if (e->kind == AIRDB_BREAKPOINT || e->kind == AIRDB_STEP) {
    fputs(",\"source\":",stdout); json_string(e->source);
    fputs(",\"function\":",stdout); json_string(e->function);
    printf(",\"line\":%" PRIu32 ",\"function_offset\":%" PRIu32,e->line,e->function_offset);
    if (e->kind == AIRDB_STEP) printf(",\"instructions\":%" PRIu32,e->instructions);
    if (e->registers) report_registers(e->registers);
    if (e->frames && e->frame_count) report_backtrace(e->frames, e->frame_count);
  }
  puts("}"); fflush(stdout);
}
static int parse_run_flags(int argc, char **argv, int first_opt, int *show_registers,
                           int *show_backtrace, int *interactive) {
  *show_registers = 0;
  *show_backtrace = 0;
  *interactive = 0;
  for (int i = first_opt; i < argc; ++i) {
    if (!strcmp(argv[i],"--registers") && !*show_registers) *show_registers = 1;
    else if (!strcmp(argv[i],"--backtrace") && !*show_backtrace) *show_backtrace = 1;
    else if ((!strcmp(argv[i],"-i") || !strcmp(argv[i],"--interactive")) && !*interactive) *interactive = 1;
    else return 0;
  }
  return 1;
}
#endif

static void local_json(const AirReflectDebugLocal *v) {
  fputs("{\"name\":",stdout); json_string(v->name);
  fputs(",\"type\":",stdout); json_string(v->type_name ? v->type_name : "");
  printf(",\"legacy_register\":%" PRId32 ",\"legacy_offset\":%" PRId32
         ",\"pointer_stars\":%" PRIu32 ",\"total_elements\":%" PRIu32 "}",
         v->legacy_register,v->legacy_offset,v->pointer_stars,v->total_elements);
}

static int run_elf_offline(int argc, char **argv) {
  if (argc < 4) return usage(stderr);
  const char *why = NULL;
  ElfDbg *db = elf_dbg_open(argv[2], &why);
  if (!db) { fprintf(stderr,"airdb: %s\n",why); return 1; }
  int rc = 0;
  if (!strcmp(argv[3],"stats") && argc == 4) {
    ElfDbgStats s = elf_dbg_stats(db);
    printf("{\"functions\":%zu,\"functions_with_lines\":%zu,\"line_rows\":%zu,\"files\":%zu,"
           "\"reflect_types\":%zu,\"reflect_funcs\":%zu,\"elf_type\":%u}\n",
           s.functions,s.functions_with_lines,s.line_rows,s.files,
           s.reflect_types,s.reflect_funcs,(unsigned)s.elf_type);
  } else if (!strcmp(argv[3],"function") && argc == 5) {
    const ElfDbgFunction *fn = elf_dbg_function(db,argv[4]);
    if (!fn) { fputs("airdb: no matching ELF function\n",stderr); rc = 3; }
    else {
      fputs("{\"function\":",stdout); json_string(fn->name);
      fputs(",\"source\":",stdout); json_string(fn->source);
      printf(",\"addr\":\"0x%" PRIx64 "\",\"extent\":%" PRIu64
             ",\"first_line\":%" PRIu32 ",\"last_line\":%" PRIu32
             ",\"mapped_lines\":%" PRIu32 ",\"declarations\":[",
             fn->addr,fn->size,fn->first_line,fn->last_line,fn->mapped_lines);
      for (size_t i = 0; i < fn->nlocals; ++i) {
        if (i) putchar(',');
        local_json(&fn->locals[i]);
      }
      fputs("]}\n",stdout);
    }
  } else if (!strcmp(argv[3],"locals") && argc == 5) {
    const ElfDbgFunction *fn = elf_dbg_function(db,argv[4]);
    if (!fn) { fputs("airdb: no matching ELF function\n",stderr); rc = 3; }
    else {
      fputs("{\"function\":",stdout); json_string(fn->name);
      fputs(",\"locals\":[",stdout);
      for (size_t i = 0; i < fn->nlocals; ++i) {
        if (i) putchar(',');
        local_json(&fn->locals[i]);
      }
      fputs("]}\n",stdout);
    }
  } else if (!strcmp(argv[3],"line") && argc == 6) {
    uint32_t line = 0;
    if (!number(argv[5],1,&line) || !line) { elf_dbg_close(db); return usage(stderr); }
    uint64_t addr = 0; uint32_t off = 0; const char *src = "";
    if (!elf_dbg_exact_line(db,NULL,argv[4],line,&addr,&off,&src)) {
      fputs("airdb: no matching DWARF source row in ELF function\n",stderr);
      rc = 3;
    } else {
      fputs("{\"function\":",stdout); json_string(argv[4]);
      fputs(",\"source\":",stdout); json_string(src);
      printf(",\"line\":%" PRIu32 ",\"addr\":\"0x%" PRIx64 "\",\"function_offset\":%" PRIu32 "}\n",
             line,addr,off);
    }
  } else if (!strcmp(argv[3],"pc") && argc == 5) {
    uint64_t addr = 0;
    if (!number64(argv[4],&addr)) { elf_dbg_close(db); return usage(stderr); }
    const char *fn = "", *src = ""; uint32_t line = 0, off = 0;
    if (!elf_dbg_pc(db,addr,&fn,&src,&line,&off)) {
      fputs("airdb: address is outside mapped ELF functions and lines\n",stderr);
      rc = 3;
    } else {
      fputs("{\"function\":",stdout); json_string(fn);
      fputs(",\"source\":",stdout); json_string(src);
      printf(",\"line\":%" PRIu32 ",\"addr\":\"0x%" PRIx64 "\",\"function_offset\":%" PRIu32 "}\n",
             line,addr,off);
    }
  } else {
    elf_dbg_close(db);
    return usage(stderr);
  }
  elf_dbg_close(db);
  return rc;
}

enum Command { STATS, FUNCTION, LINE, OFFSET, PC };
static int run_cli(int argc, char **argv,
                   const HcrtPathChar *bin, const HcrtPathChar *dbg) {
  if (argc == 2 && !strcmp(argv[1],"--help")) return usage(stdout);
  if (argc > 1 && !strcmp(argv[1],"elf")) return run_elf_offline(argc,argv);
#if defined(AIWN_EXPERIMENTAL_AIRDB_RUN)
  if (argc > 1 && !strcmp(argv[1],"run-holyc")) {
    uint32_t line;
    int show_registers = 0, show_backtrace = 0, interactive = 0;
    if (argc < 8 || argc > 11 || !number(argv[7],1,&line) || !line ||
        !parse_run_flags(argc,argv,8,&show_registers,&show_backtrace,&interactive)) return usage(stderr);
    const char *error;
    int ok = interactive
           ? airdb_live_repl_holyc(argv[2],argv[3],argv[4],argv[5],argv[6],line,&error)
           : airdb_live_run(argv[2],argv[3],argv[4],argv[5],argv[6],line,
                            show_registers,show_backtrace,report,&error);
    if (!ok) {
      fprintf(stderr,"airdb: %s\n",error);
      return 1;
    }
    return 0;
  }
  if (argc > 1 && !strcmp(argv[1],"run-elf")) {
    uint32_t line;
    int show_registers = 0, show_backtrace = 0, interactive = 0;
    if (argc < 6 || argc > 9 || !number(argv[5],1,&line) || !line ||
        !parse_run_flags(argc,argv,6,&show_registers,&show_backtrace,&interactive)) return usage(stderr);
    const char *error;
    int ok = interactive
           ? airdb_live_repl_elf(argv[2],argv[3],argv[4],line,&error)
           : airdb_live_run_elf(argv[2],argv[3],argv[4],line,
                                show_registers,show_backtrace,report,&error);
    if (!ok) {
      fprintf(stderr,"airdb: %s\n",error);
      return 1;
    }
    return 0;
  }
  if (argc > 2 && !strcmp(argv[1],"repl")) {
    const char *error = NULL;
    if (!strcmp(argv[2],"elf") && argc >= 4 && argc <= 6) {
      uint32_t line = 0;
      const char *fn = argc >= 5 ? argv[4] : NULL;
      if (argc == 6 && (!number(argv[5],1,&line) || !line)) return usage(stderr);
      if (!airdb_live_repl_elf(argv[3],NULL,fn,line,&error)) {
        fprintf(stderr,"airdb: %s\n",error);
        return 1;
      }
      return 0;
    }
    if (!strcmp(argv[2],"holyc") && argc >= 8 && argc <= 9) {
      uint32_t line = 0;
      if (argc == 9 && (!number(argv[8],1,&line) || !line)) return usage(stderr);
      if (!airdb_live_repl_holyc(argv[3],argv[4],argv[5],argv[6],argv[7],line,&error)) {
        fprintf(stderr,"airdb: %s\n",error);
        return 1;
      }
      return 0;
    }
    return usage(stderr);
  }
#endif
  if (argc < 5 || strcmp(argv[1],"hcrt")) return usage(stderr);
  static const char *const commands[] = {"stats","function","line","offset","pc"};
  static const int counts[] = {5,6,7,7,6};
  enum Command cmd;
  for (cmd=STATS; cmd<=PC; ++cmd) if (!strcmp(argv[4],commands[cmd])) break;
  uint32_t value = 0;
  if (cmd > PC || argc != counts[cmd] ||
      (cmd >= LINE && !number(argv[cmd == PC ? 5 : 6],cmd == LINE,&value))) return usage(stderr);
  const char *why;
  HcrtDb *db = hcrt_open(bin,dbg,&why);
  if (!db) { fprintf(stderr,"airdb: %s\n",why); return 1; }
  if (cmd == STATS) {
    HcrtStats s = hcrt_stats(db);
    printf("{\"functions\":%zu,\"functions_with_lines\":%zu,\"help_files\":%zu,"
           "\"archive_bytes\":%zu,\"debug_bytes\":%zu}\n",
           s.functions,s.with_lines,s.help_files,s.archive_bytes,s.debug_bytes);
    hcrt_close(db);
    return 0;
  }
  const HcrtFunction *f = cmd == PC ? hcrt_pc(db,value) : hcrt_function(db,argv[5]);
  int rc = 0;
  if (!f) {
    fputs("airdb: no matching legacy HCRT function\n",stderr);
    rc = 3;
  } else if (cmd == FUNCTION) {
    describe(f);
  } else if (cmd == LINE) {
    uint32_t off = 0;
    int found = hcrt_line(f,value,&off);
    if (found < 0) {
      fputs("airdb: source line is outside the function's recorded span\n",stderr);
      rc = 3;
    } else {
      common(f);
      printf(",\"line\":%" PRIu32 ",\"mapped\":%s",value,found ? "true" : "false");
      if (found) printf(",\"module_pc\":%" PRIu32 ",\"function_offset\":%" PRIu32,f->module_pc+off,off);
      puts("}");
    }
  } else {
    uint32_t off = cmd == PC ? value-f->module_pc : value;
    uint32_t line = hcrt_offset(f,off);
    if (!line) {
      fputs("airdb: offset is outside the function's recorded extent\n",stderr);
      rc = 3;
    } else {
      common(f);
      printf(",\"line\":%" PRIu32 ",\"module_pc\":%" PRIu32 ",\"function_offset\":%" PRIu32 "}\n",
             line,f->module_pc+off,off);
    }
  }
  hcrt_close(db);
  return rc;
}

#ifdef _WIN32
static char *utf8_arg(const wchar_t *arg) {
  int n = WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,arg,-1,NULL,0,NULL,NULL);
  if (!n) return NULL;
  char *out = malloc((size_t)n);
  if (out && !WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,arg,-1,out,n,NULL,NULL)) {
    free(out);
    return NULL;
  }
  return out;
}

int wmain(int argc, wchar_t **argv) {
  /* Do not round-trip the two host filenames through the active ANSI code
   * page. Keep them UTF-16 for _wfopen; convert only the command tokens. */
  char *args[7] = {0}; /* The offline command has at most seven arguments. */
  if (argc > (int)(sizeof args / sizeof *args)) return usage(stderr);
  int rc = 2;
  for (int i = 1; i < argc; ++i) {
    if (i == 2 || i == 3) continue;
    if (!(args[i] = utf8_arg(argv[i]))) {
      usage(stderr);
      goto done;
    }
  }
  rc = run_cli(argc,args,argc > 2 ? argv[2] : NULL,argc > 3 ? argv[3] : NULL);
done:
  for (int i = 1; i < argc; ++i) free(args[i]);
  return rc;
}
#else
int main(int argc, char **argv) {
  return run_cli(argc,argv,argc > 2 ? argv[2] : NULL,argc > 3 ? argv[3] : NULL);
}
#endif
