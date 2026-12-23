/* Read-only native x86-64 legacy HCRT symbol/source lookup. Parse the BIN
 * header/import stream, never execute a module, and never apply relocations.
 * Wire contracts: runtime/loader/loader.c LoadPass1+2 and Src/AIWNIOS_CodeGen.HC DbgInfoRead. */
#include "hcrt.h"
#include "hcrt_archive.h"
#include "air/sort.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BIN_HEADER = 32, HTT_FUN = 0x40, HTT_HELP_FILE = 0x8000, HTF_PUBLIC = 0x01000000,
       MAX_BIN = 64 * 1024 * 1024, MAX_DBG = 16 * 1024 * 1024 + 17,
       MAX_FUNCTIONS = 16384, MAX_EXPORTS = 65536, MAX_LINE = 500000 };
typedef struct { const uint8_t *p, *end; } Cursor;
typedef struct { const char *name; uint32_t address; } HcrtExport;
struct HcrtDb {
  uint8_t *debug;
  HcrtFunction *functions;
  HcrtFunction **by_pc;
  HcrtStats stats;
};

static uint32_t le32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p+4)<<32; }
static int32_t signed32(uint32_t x) {
  return x <= INT32_MAX ? (int32_t)x : (int32_t)((int64_t)x - INT64_C(0x100000000));
}
static size_t left(const Cursor *c) { return (size_t)(c->end-c->p); }
static const uint8_t *take(Cursor *c, size_t n) {
  if (n > left(c)) return NULL;
  const uint8_t *p = c->p;
  c->p += n;
  return p;
}
static const char *string(Cursor *c) {
  const uint8_t *p = c->p, *end = memchr(p, 0, left(c));
  if (!end) return NULL;
  c->p = end + 1;
  return (const char *)p;
}
static uint8_t *read_bounded(const HcrtPathChar *path, size_t bound, size_t *n) {
#ifdef _WIN32
  FILE *fp = _wfopen(path, L"rb");
#else
  FILE *fp = fopen(path, "rb");
#endif
  if (!fp) return NULL;
  long len;
  if (fseek(fp, 0, SEEK_END) || (len=ftell(fp)) <= 0 || (uint64_t)len > bound ||
      fseek(fp, 0, SEEK_SET)) { fclose(fp); return NULL; }
  uint8_t *out = malloc((size_t)len);
  if (out && (fread(out, 1, (size_t)len, fp) != (size_t)len || fgetc(fp) != EOF || ferror(fp))) {
    free(out); out = NULL;
  }
  fclose(fp);
  *n = (size_t)len;
  return out;
}
static int export_cmp(const void *a, const void *b) {
  return strcmp(((const HcrtExport *)a)->name, ((const HcrtExport *)b)->name);
}
static int function_cmp(const void *a, const void *b) {
  return strcmp(((const HcrtFunction *)a)->name, ((const HcrtFunction *)b)->name);
}
static int pc_cmp(const void *a, const void *b) {
  uint32_t x = (*(HcrtFunction *const *)a)->module_pc, y = (*(HcrtFunction *const *)b)->module_pc;
  return (x > y) - (x < y);
}
/* Export names may repeat; locate_export rejects ambiguity, so which
 * duplicate comes first does not matter. */
static inline int hcrt_export_less(HcrtExport a,HcrtExport b){return strcmp(a.name,b.name)<0;}
AIR_DEFINE_SORT(hcrt_export_sort,HcrtExport,hcrt_export_less)
/* Duplicate function names are rejected right after the sort. */
static inline int hcrt_function_less(HcrtFunction a,HcrtFunction b){return strcmp(a.name,b.name)<0;}
AIR_DEFINE_SORT(hcrt_function_sort,HcrtFunction,hcrt_function_less)
/* pc_cmp compares only module_pc; equal-pc functions are caught by the
 * overlap check, so the stable tie order is harmless and deterministic. */
static inline int hcrt_pc_less(HcrtFunction *a,HcrtFunction *b){return a->module_pc<b->module_pc;}
AIR_DEFINE_SORT(hcrt_pc_sort,HcrtFunction *,hcrt_pc_less)
static int locate_export(const HcrtExport *rows, size_t n, const char *name, uint32_t *address) {
  size_t lo = 0, hi = n;
  while (lo < hi) {
    size_t m = lo + (hi-lo)/2;
    if (strcmp(rows[m].name, name) < 0) lo = m + 1;
    else hi = m;
  }
  if (lo == n || strcmp(rows[lo].name, name) ||
      (lo + 1 < n && !strcmp(rows[lo+1].name, name))) return 0;
  *address = rows[lo].address;
  return 1;
}

/* Native x86 patch record types from Src/KernelA.HH. Ignore legacy bytes
 * after IET_END: the writer copies 31 trailing bytes but only zeros 16. */
static int bin_exports(const uint8_t *data, size_t n, HcrtExport *rows, size_t *count, size_t *image) {
  if (n <= BIN_HEADER || data[0] != 0xeb || data[1] != BIN_HEADER - 2 || data[2] > 30 ||
      data[3] || memcmp(data + 4,"X86\0",4) || le64(data+24) != n) return 0;
  uint64_t patch = le64(data+16);
  if (patch <= BIN_HEADER || patch >= n) return 0;
  *image = (size_t)patch - BIN_HEADER;
  Cursor c = {data+(size_t)patch,data+n};
  while (left(&c)) {
    const unsigned type = *c.p++;
    if (!type) {
      hcrt_export_sort(rows, *count);
      return *count != 0;
    }
    const uint8_t *head = take(&c, 4);
    if (!head) return 0;
    uint32_t value = le32(head);
    if (type >= 2 && type <= 12 && !take(&c,4)) return 0;
    const char *name = string(&c);
    if (!name) return 0;
    switch (type) {
      case 16: case 18: // relative exports, not necessarily functions
        if (!*name || value >= *image || *count >= MAX_EXPORTS) return 0;
        rows[(*count)++] = (HcrtExport){name, value};
        break;
      case 17: case 19: // immediate exports have no module address
        if (!*name) return 0;
        break;
      case 20: // absolute adjustment sites
      case 21: case 22: case 23: case 24: { // heap templates + patch sites
        if (type == 21 || type == 22) {
          const uint8_t *len = take(&c,4);
          if (!len || le32(len) > MAX_BIN) return 0;
        } else if (type == 23 || type == 24) {
          const uint8_t *len = take(&c,8);
          if (!len || le64(len) > left(&c) || !take(&c,(size_t)le64(len))) return 0;
        }
        unsigned width = type == 20 ? 4 : 8;
        if (value > left(&c)/width) return 0;
        for (uint32_t j = 0; j < value; ++j) {
          uint32_t site = le32(take(&c,width));
          if (site > *image || *image - site < 8) return 0;
        }
        break;
      }
      case 2: case 3: case 4: case 5: case 6: case 7: case 8:
      case 9: case 10: case 11: case 12: case 13: case 14:
      case 25: case 26: case 27:
        if (value >= *image) return 0;
        break;
      default: return 0; // not the scoped native x86 layout
    }
  }
  return 0;
}

static int read_local(Cursor *c, HcrtLocal *local) {
  const char *name = string(c);
  const char *type = string(c);
  const uint8_t *p = take(c,16);
  if (!name || !*name || !type || !p || le32(p+8) > 4) return 0;
  *local = (HcrtLocal){name,type,signed32(le32(p)),signed32(le32(p+4)),le32(p+8),le32(p+12)};
  return 1;
}
static int parse_debug(HcrtDb *db, size_t length, const HcrtExport *exp, size_t nexp,
                       size_t image, const char **why) {
  Cursor c = {db->debug,db->debug + length};
  const char *malformed = "malformed or unsupported legacy HCRT debug record";
  while (left(&c)) {
    const uint8_t *head = take(&c,8);
    if (!head) goto bad;
    uint64_t type = le64(head);
    const char *name = string(&c);
    const char *source = string(&c);
    if (!name || !*name || !source) goto bad;
    if (type == HTT_HELP_FILE) { ++db->stats.help_files; continue; }
    if ((type != HTT_FUN && type != (HTT_FUN | HTF_PUBLIC)) || !*source ||
        db->stats.functions >= MAX_FUNCTIONS) goto bad;
    const char *help = string(&c);
    const uint8_t *span = take(&c,8);
    if (!help || !span) goto bad;
    uint32_t lo = le32(span), hi = le32(span+4);
    if (!lo || hi < lo || hi > MAX_LINE) goto bad;
    size_t n = (size_t)(hi-lo+1);
    const uint8_t *rows = take(&c,4*(n+1));
    const uint8_t *frame = take(&c,8);
    if (!rows || !frame || le32(rows)) goto bad;
    uint32_t extent = le32(rows+4*n), address = 0;
    if (!locate_export(exp,nexp,name,&address)) {
      *why = "DBG function has no unique relative BIN export";
      return 0;
    }
    if (!extent || address >= image || extent > image - address) {
      *why = "DBG function extent exceeds the native BIN image";
      return 0;
    }
    uint32_t mapped = 1;
    for (size_t i = 1; i < n; ++i) {
      uint32_t at = le32(rows+4*i);
      if (at >= extent) goto bad;
      mapped += at != 0;
    }
    const uint8_t *locals = c.p;
    uint32_t nlocals = le32(frame+4);
    if (nlocals > left(&c)/18) goto bad;
    for (uint32_t i = 0; i < nlocals; ++i) {
      HcrtLocal local;
      if (!read_local(&c,&local)) goto bad;
    }
    db->functions[db->stats.functions++] = (HcrtFunction){name,source,help,lo,hi,address,extent,
      le32(frame),nlocals,mapped,rows,locals,c.p};
    db->stats.with_lines += mapped > 1;
  }
  size_t n = db->stats.functions;
  if (!n) goto bad;
  hcrt_function_sort(db->functions,n);
  for (size_t i = 0; i < n; ++i) {
    if (i && !function_cmp(&db->functions[i-1],&db->functions[i])) goto bad;
    db->by_pc[i] = &db->functions[i];
  }
  hcrt_pc_sort(db->by_pc,n);
  for (size_t i = 1; i < n; ++i)
    if (db->by_pc[i-1]->module_pc + db->by_pc[i-1]->extent > db->by_pc[i]->module_pc) {
      *why = "overlapping legacy HCRT function extents";
      return 0;
    }
  return 1;
bad:
  *why = malformed;
  return 0;
}

HcrtDb *hcrt_open(const HcrtPathChar *bin_path, const HcrtPathChar *dbg_path, const char **error) {
  HcrtDb *db = calloc(1,sizeof *db);
  HcrtExport *exp = NULL;
  uint8_t *bin = NULL, *archive = NULL;
  size_t bytes = 0, image = 0, nexp = 0;
  *error = "out of memory building legacy HCRT index";
  if (!db) return NULL;
  db->functions = malloc(MAX_FUNCTIONS * sizeof *db->functions);
  db->by_pc = malloc(MAX_FUNCTIONS * sizeof *db->by_pc);
  exp = malloc(MAX_EXPORTS * sizeof *exp);
  if (!db->functions || !db->by_pc || !exp) goto fail;
  *error = "cannot read bounded native HCRT BIN";
  bin = read_bounded(bin_path,MAX_BIN,&bytes);
  if (!bin) goto fail;
  *error = "malformed or unsupported native x86 HCRT BIN header or patch table";
  if (!bin_exports(bin,bytes,exp,&nexp,&image)) goto fail;
  *error = "cannot read bounded legacy HCRT debug archive";
  archive = read_bounded(dbg_path,MAX_DBG,&db->stats.archive_bytes);
  if (!archive) goto fail;
  *error = "malformed or unsupported legacy HCRT debug archive";
  if (!hcrt_expand(archive,db->stats.archive_bytes,&db->debug,&db->stats.debug_bytes) ||
      !parse_debug(db,db->stats.debug_bytes,exp,nexp,image,error)) goto fail;
  free(exp); free(bin); free(archive);
  *error = NULL;
  return db;
fail:
  free(exp); free(bin); free(archive);
  hcrt_close(db);
  return NULL;
}
void hcrt_close(HcrtDb *db) {
  if (!db) return;
  free(db->by_pc); free(db->functions); free(db->debug); free(db);
}
HcrtStats hcrt_stats(const HcrtDb *db) { return db->stats; }
const HcrtFunction *hcrt_function(const HcrtDb *db, const char *name) {
  const HcrtFunction key = {.name=name};
  return bsearch(&key,db->functions,db->stats.functions,sizeof *db->functions,function_cmp);
}
const HcrtFunction *hcrt_pc(const HcrtDb *db, uint32_t pc) {
  size_t lo = 0, hi = db->stats.functions;
  while (lo < hi) {
    size_t m = lo + (hi-lo)/2;
    if (db->by_pc[m]->module_pc <= pc) lo = m + 1;
    else hi = m;
  }
  const HcrtFunction *f = lo ? db->by_pc[lo-1] : NULL;
  return f && pc - f->module_pc < f->extent ? f : NULL;
}
int hcrt_line(const HcrtFunction *f, uint32_t line, uint32_t *off) {
  if (line < f->first_line || line > f->last_line) return -1;
  *off = le32(f->rows + 4*(line-f->first_line));
  return *off || line == f->first_line;
}
uint32_t hcrt_offset(const HcrtFunction *f, uint32_t off) {
  if (off >= f->extent) return 0;
  uint32_t best = f->first_line, dist = off;
  for (uint32_t i = 1; dist && i <= f->last_line-f->first_line; ++i) {
    uint32_t at = le32(f->rows+4*i);
    uint32_t d = at < off ? off-at : at-off;
    if (at && d < dist) { best = f->first_line+i; dist = d; }
  }
  return best;
}
HcrtLocals hcrt_locals(const HcrtFunction *f) {
  return (HcrtLocals){f->locals,f->locals_end,f->nlocals};
}
int hcrt_next_local(HcrtLocals *it, HcrtLocal *v) {
  if (!it->remaining) return 0;
  Cursor c = {it->next,it->end};
  if (!read_local(&c,v)) return 0;
  it->next = c.p;
  --it->remaining;
  return 1;
}
