/* Minimal ELF64 + DWARF32 (.debug_line v2-v5) reader for airdb.
 *
 * Why a dedicated reader instead of shelling out to addr2line/objdump:
 * airdb runs standalone without GDB/binutils, needs exact first-row line
 * matching for software breakpoints, and must distinguish stripped/-g0
 * outputs from valid debugged C23/native executables deterministically. */
#include "elf_debug.h"
#include "air/sort.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(AIRDB_HAVE_ZLIB)
#include <zlib.h>
#endif
#if defined(AIRDB_HAVE_ZSTD)
#include <zstd.h>
#endif

/* Portable ELF64 constants so offline `airdb elf` builds on any C11 host. */
#define ELF_CLASS64 2u
#define ELF_DATA2LSB 1u
#define ELF_ET_REL 1u
#define ELF_ET_EXEC 2u
#define ELF_ET_DYN 3u
#define ELF_PT_PHDR 6u
#define ELF_SHT_SYMTAB 2u
#define ELF_SHT_STRTAB 3u
#define ELF_SHT_PROGBITS 1u
#define ELF_STT_FUNC 2u
#define ELF_SHF_COMPRESSED 0x800u
#define ELFCOMPRESS_ZLIB 1u
#define ELFCOMPRESS_ZSTD 2u
/* Debug sections of real images stay far below this; it bounds a hostile
 * compressed header before malloc. */
enum { AIRDB_MAX_DECOMPRESSED = 1 << 30 };

typedef struct {
  uint64_t addr;
  uint32_t line;
  uint32_t file_idx;
  uint8_t end_seq;
} LineRow;

struct ElfDbg {
  unsigned char *buf;
  size_t len;
  uint16_t elf_type;
  uint64_t phdr_vaddr;
  const unsigned char *eh_frame;
  size_t eh_frame_sz;
  uint64_t eh_frame_addr;
  const unsigned char *loclists;
  size_t loclists_sz;
  const unsigned char *debug_addr;
  size_t debug_addr_sz;
  char **files;
  size_t nfiles, cfiles;
  LineRow *rows;
  size_t nrows, crows;
  ElfDbgFunction *funcs;
  size_t nfuncs, cfuncs;
  /* Name -> 1-based function index, for attach_locals and elf_dbg_function. */
  size_t *func_name_index, func_name_cap;
  /* Sorted start addresses parallel to funcs[]: binary searches then touch
   * one 8-byte entry per probe instead of a 96-byte record. */
  uint64_t *func_addrs;
  /* Decompressed copies of SHF_COMPRESSED / .zdebug_* sections. The raw ELF
   * image stays immutable; parsers keep working on plain pointers. */
  unsigned char **decomp;
  size_t ndecomp, cdecomp;
  int compressed_unsupported; /* 1 zlib missing, 2 zstd, 3 unknown codec */
#if defined(AIR_ENABLE_REFLECTION)
  AirReflectRegistry reflect;
  int has_reflect;
#endif
};

static uint16_t rd16(const unsigned char *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static uint32_t rd32(const unsigned char *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const unsigned char *p) {
  return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static int grow_buf(void **ptr, size_t *cap, size_t need, size_t elem) {
  if (need <= *cap) return 1;
  size_t next = *cap ? *cap : 64;
  while (next < need) {
    if (next > SIZE_MAX / 2 / elem) return 0;
    next *= 2;
  }
  void *q = realloc(*ptr, next * elem);
  if (!q) return 0;
  *ptr = q;
  *cap = next;
  return 1;
}

/* Hand a decompressed section to the ElfDbg ownership list. */
static int own_decompressed(ElfDbg *db, unsigned char *data) {
  if (!grow_buf((void **)&db->decomp, &db->cdecomp, db->ndecomp + 1, sizeof *db->decomp)) {
    free(data);
    return 0;
  }
  db->decomp[db->ndecomp++] = data;
  return 1;
}

/* Decode an ELF SHF_COMPRESSED section, or a legacy GNU ".zdebug_*" one, into
 * module-owned memory. Returns 0 when the section is unreadable or uses an
 * unsupported compression type; db->compressed_unsupported records the latter
 * so the caller can explain the failure instead of reporting stripped debug. */
static int decompress_section(ElfDbg *db, const unsigned char *data, size_t size,
                              const char *name, const unsigned char **out,
                              size_t *out_size) {
  const unsigned char *payload = data;
  size_t payload_size = size;
  uint64_t want = 0;
  int zlib_codec = 1; /* legacy .zdebug_ is always zlib */
  if (!strncmp(name, ".zdebug_", 8)) {
    /* GNU legacy layout: "ZLIB", 8-byte big-endian uncompressed size, stream. */
    if (size < 12 || memcmp(data, "ZLIB", 4)) return 0;
    for (unsigned i = 0; i < 8; ++i) want = (want << 8) | data[4 + i];
    payload = data + 12;
    payload_size = size - 12;
  } else {
    /* Elf64_Chdr: type, reserved, uncompressed size, alignment. */
    if (size < 24) return 0;
    uint32_t ch_type = rd32(data);
    if (rd32(data + 4) != 0) return 0;
    want = rd64(data + 8);
    if (ch_type == ELFCOMPRESS_ZLIB) {
      zlib_codec = 1;
    } else if (ch_type == ELFCOMPRESS_ZSTD) {
      zlib_codec = 0;
    } else {
      db->compressed_unsupported = 3;
      return 0;
    }
    payload = data + 24;
    payload_size = size - 24;
  }
  if (!want || want > AIRDB_MAX_DECOMPRESSED) return 0;
  unsigned char *buf = malloc((size_t)want);
  if (!buf) return 0;
  if (zlib_codec) {
#if defined(AIRDB_HAVE_ZLIB)
    uLongf got = (uLongf)want;
    if (uncompress(buf, &got, payload, (uLong)payload_size) != Z_OK || got != want) {
      free(buf);
      return 0;
    }
#else
    db->compressed_unsupported = 1;
    free(buf);
    return 0;
#endif
  } else {
#if defined(AIRDB_HAVE_ZSTD)
    size_t got = ZSTD_decompress(buf, (size_t)want, payload, payload_size);
    if (ZSTD_isError(got) || got != want) {
      free(buf);
      return 0;
    }
#else
    db->compressed_unsupported = 2;
    free(buf);
    return 0;
#endif
  }
  if (!own_decompressed(db, buf)) return 0;
  *out = buf;
  *out_size = (size_t)want;
  return 1;
}

static int read_uleb(const unsigned char *p, const unsigned char *end,
                     const unsigned char **next, uint64_t *out) {
  uint64_t val = 0;
  unsigned shift = 0;
  while (p < end) {
    unsigned char b = *p++;
    if (shift < 64) val |= (uint64_t)(b & 0x7fu) << shift;
    if (!(b & 0x80u)) { *next = p; *out = val; return 1; }
    shift += 7;
    if (shift >= 70) return 0;
  }
  return 0;
}

static int read_sleb(const unsigned char *p, const unsigned char *end,
                     const unsigned char **next, int64_t *out) {
  uint64_t val = 0;
  unsigned shift = 0;
  unsigned char b = 0;
  while (p < end) {
    b = *p++;
    if (shift < 64) val |= (uint64_t)(b & 0x7fu) << shift;
    shift += 7;
    if (!(b & 0x80u)) {
      if (shift < 64 && (b & 0x40u)) val |= (~UINT64_C(0)) << shift;
      *next = p;
      *out = (int64_t)val;
      return 1;
    }
    if (shift >= 70) return 0;
  }
  return 0;
}

static const char *read_cstr(const unsigned char *p, const unsigned char *end,
                             const unsigned char **next) {
  const unsigned char *z = memchr(p, 0, (size_t)(end - p));
  if (!z) return NULL;
  *next = z + 1;
  return (const char *)p;
}

static int add_file(ElfDbg *db, const char *dir, const char *name, uint32_t *out_idx) {
  char *joined = NULL;
  if (dir && *dir && name[0] != '/') {
    size_t dl = strlen(dir), nl = strlen(name);
    int need_slash = dir[dl - 1] != '/';
    joined = malloc(dl + (size_t)need_slash + nl + 1);
    if (!joined) return 0;
    memcpy(joined, dir, dl);
    if (need_slash) joined[dl++] = '/';
    memcpy(joined + dl, name, nl + 1);
  } else {
    size_t nl = strlen(name);
    joined = malloc(nl + 1);
    if (!joined) return 0;
    memcpy(joined, name, nl + 1);
  }
  if (!grow_buf((void **)&db->files, &db->cfiles, db->nfiles + 1, sizeof *db->files)) {
    free(joined);
    return 0;
  }
  *out_idx = (uint32_t)db->nfiles;
  db->files[db->nfiles++] = joined;
  return 1;
}

static int add_row(ElfDbg *db, uint64_t addr, uint32_t line, uint32_t file_idx, uint8_t end_seq) {
  if (!grow_buf((void **)&db->rows, &db->crows, db->nrows + 1, sizeof *db->rows)) return 0;
  db->rows[db->nrows++] = (LineRow){.addr = addr, .line = line, .file_idx = file_idx, .end_seq = end_seq};
  return 1;
}

/* Skip a DWARF5 form value in directory/file entry tables, extracting string
 * or udata when requested. Keeps v5 parsing compact without full .debug_str. */
static int read_v5_form(const unsigned char **pp, const unsigned char *end,
                        uint64_t form, const unsigned char *line_str, size_t line_str_len,
                        const unsigned char *debug_str, size_t debug_str_len,
                        const char **out_str, uint64_t *out_u64) {
  const unsigned char *p = *pp;
  if (out_str) *out_str = NULL;
  if (out_u64) *out_u64 = 0;
  switch (form) {
    case 0x08: { /* DW_FORM_string */
      const char *s = read_cstr(p, end, &p);
      if (!s) return 0;
      if (out_str) *out_str = s;
      *pp = p;
      return 1;
    }
    case 0x0e: /* DW_FORM_strp */
    case 0x1f: { /* DW_FORM_line_strp */
      if ((size_t)(end - p) < 4) return 0;
      uint32_t off = rd32(p);
      p += 4;
      const unsigned char *tbl = form == 0x1f ? line_str : debug_str;
      size_t tlen = form == 0x1f ? line_str_len : debug_str_len;
      if (tbl && off < tlen) {
        const unsigned char *z = memchr(tbl + off, 0, tlen - off);
        if (z && out_str) *out_str = (const char *)(tbl + off);
      }
      *pp = p;
      return 1;
    }
    case 0x0b: /* DW_FORM_data1 */
      if ((size_t)(end - p) < 1) return 0;
      if (out_u64) *out_u64 = p[0];
      *pp = p + 1;
      return 1;
    case 0x05: /* DW_FORM_data2 */
      if ((size_t)(end - p) < 2) return 0;
      if (out_u64) *out_u64 = rd16(p);
      *pp = p + 2;
      return 1;
    case 0x06: /* DW_FORM_data4 */
      if ((size_t)(end - p) < 4) return 0;
      if (out_u64) *out_u64 = rd32(p);
      *pp = p + 4;
      return 1;
    case 0x07: /* DW_FORM_data8 */
      if ((size_t)(end - p) < 8) return 0;
      if (out_u64) *out_u64 = rd64(p);
      *pp = p + 8;
      return 1;
    case 0x0f: { /* DW_FORM_udata */
      uint64_t v = 0;
      if (!read_uleb(p, end, &p, &v)) return 0;
      if (out_u64) *out_u64 = v;
      *pp = p;
      return 1;
    }
    case 0x1e: /* DW_FORM_data16 (e.g. MD5 checksum) */
      if ((size_t)(end - p) < 16) return 0;
      *pp = p + 16;
      return 1;
    default:
      return 0;
  }
}

static int parse_debug_line(ElfDbg *db, const unsigned char *sec, size_t sec_len,
                            const unsigned char *line_str, size_t line_str_len,
                            const unsigned char *debug_str, size_t debug_str_len) {
  const unsigned char *p = sec, *end = sec + sec_len;
  while (p < end) {
    if ((size_t)(end - p) < 10) return 0;
    uint32_t unit_len = rd32(p);
    p += 4;
    if (unit_len == 0xffffffffu || unit_len == 0 || (size_t)(end - p) < unit_len) return 0;
    const unsigned char *unit_end = p + unit_len;
    uint16_t version = rd16(p);
    p += 2;
    if (version < 2 || version > 5) return 0;

    uint8_t addr_size = 8;
    if (version == 5) {
      if ((size_t)(unit_end - p) < 2) return 0;
      addr_size = p[0];
      p += 2; /* address_size + segment_selector_size */
    }
    if ((size_t)(unit_end - p) < 4) return 0;
    uint32_t hdr_len = rd32(p);
    p += 4;
    if ((size_t)(unit_end - p) < hdr_len) return 0;
    const unsigned char *prog = p + hdr_len;

    if ((size_t)(prog - p) < 5) return 0;
    uint8_t min_insn_len = *p++;
    uint8_t max_ops = version >= 4 ? *p++ : 1;
    (void)max_ops;
    if ((size_t)(prog - p) < 4) return 0;
    uint8_t default_is_stmt = *p++;
    int8_t line_base = (int8_t)*p++;
    uint8_t line_range = *p++;
    uint8_t opcode_base = *p++;
    if (!min_insn_len || !line_range || !opcode_base) return 0;
    if ((size_t)(prog - p) < (size_t)(opcode_base - 1)) return 0;
    const unsigned char *std_lengths = p;
    p += opcode_base - 1;

    /* Collect compilation-unit local directories and files. */
    const char **dirs = NULL;
    size_t ndirs = 0, cdirs = 0;
    uint32_t *cu_files = NULL;
    size_t ncu_files = 0, ccu_files = 0;

    if (version < 5) {
      /* DWARF v2-v4 directory index 0 is the compilation directory (""). */
      if (!grow_buf((void **)&dirs, &cdirs, 1, sizeof *dirs)) return 0;
      dirs[ndirs++] = "";
      while (p < prog && *p != 0) {
        const char *d = read_cstr(p, prog, &p);
        if (!d || !grow_buf((void **)&dirs, &cdirs, ndirs + 1, sizeof *dirs)) {
          free(dirs); free(cu_files); return 0;
        }
        dirs[ndirs++] = d;
      }
      if (p >= prog) { free(dirs); free(cu_files); return 0; }
      p++; /* terminating NUL */
      while (p < prog && *p != 0) {
        const char *fn = read_cstr(p, prog, &p);
        uint64_t dir_idx = 0, mtime = 0, fsize = 0;
        if (!fn || !read_uleb(p, prog, &p, &dir_idx) ||
            !read_uleb(p, prog, &p, &mtime) || !read_uleb(p, prog, &p, &fsize)) {
          free(dirs); free(cu_files); return 0;
        }
        const char *dir = dir_idx < ndirs ? dirs[dir_idx] : "";
        uint32_t gidx = 0;
        if (!add_file(db, dir, fn, &gidx) ||
            !grow_buf((void **)&cu_files, &ccu_files, ncu_files + 1, sizeof *cu_files)) {
          free(dirs); free(cu_files); return 0;
        }
        cu_files[ncu_files++] = gidx;
      }
    } else {
      /* DWARF v5 directory and file tables use (content_type, form) pairs. */
      if (p >= prog) { free(dirs); free(cu_files); return 0; }
      uint8_t df_cnt = *p++;
      uint64_t df_type[16], df_form[16];
      if (df_cnt > 16) { free(dirs); free(cu_files); return 0; }
      for (uint8_t i = 0; i < df_cnt; ++i) {
        if (!read_uleb(p, prog, &p, &df_type[i]) || !read_uleb(p, prog, &p, &df_form[i])) {
          free(dirs); free(cu_files); return 0;
        }
      }
      uint64_t dcnt = 0;
      if (!read_uleb(p, prog, &p, &dcnt)) { free(dirs); free(cu_files); return 0; }
      for (uint64_t i = 0; i < dcnt; ++i) {
        const char *d = "";
        for (uint8_t j = 0; j < df_cnt; ++j) {
          const char *s = NULL;
          if (!read_v5_form(&p, prog, df_form[j], line_str, line_str_len,
                            debug_str, debug_str_len, &s, NULL)) {
            free(dirs); free(cu_files); return 0;
          }
          if (df_type[j] == 1 && s) d = s; /* DW_LNCT_path */
        }
        if (!grow_buf((void **)&dirs, &cdirs, ndirs + 1, sizeof *dirs)) {
          free(dirs); free(cu_files); return 0;
        }
        dirs[ndirs++] = d;
      }
      if (p >= prog) { free(dirs); free(cu_files); return 0; }
      uint8_t ff_cnt = *p++;
      uint64_t ff_type[16], ff_form[16];
      if (ff_cnt > 16) { free(dirs); free(cu_files); return 0; }
      for (uint8_t i = 0; i < ff_cnt; ++i) {
        if (!read_uleb(p, prog, &p, &ff_type[i]) || !read_uleb(p, prog, &p, &ff_form[i])) {
          free(dirs); free(cu_files); return 0;
        }
      }
      uint64_t fcnt = 0;
      if (!read_uleb(p, prog, &p, &fcnt)) { free(dirs); free(cu_files); return 0; }
      for (uint64_t i = 0; i < fcnt; ++i) {
        const char *fn = "";
        uint64_t dir_idx = 0;
        for (uint8_t j = 0; j < ff_cnt; ++j) {
          const char *s = NULL;
          uint64_t u = 0;
          if (!read_v5_form(&p, prog, ff_form[j], line_str, line_str_len,
                            debug_str, debug_str_len, &s, &u)) {
            free(dirs); free(cu_files); return 0;
          }
          if (ff_type[j] == 1 && s) fn = s;       /* DW_LNCT_path */
          if (ff_type[j] == 2) dir_idx = u;        /* DW_LNCT_directory_index */
        }
        const char *dir = dir_idx < ndirs ? dirs[dir_idx] : "";
        uint32_t gidx = 0;
        if (!add_file(db, dir, fn, &gidx) ||
            !grow_buf((void **)&cu_files, &ccu_files, ncu_files + 1, sizeof *cu_files)) {
          free(dirs); free(cu_files); return 0;
        }
        cu_files[ncu_files++] = gidx;
      }
    }

    /* Execute the DWARF line number state machine for this CU. */
    p = prog;
    uint64_t addr = 0;
    int64_t line = 1;
    uint64_t file_num = 1;
    (void)default_is_stmt;
    while (p < unit_end) {
      uint8_t op = *p++;
      if (op == 0) {
        uint64_t ext_len = 0;
        if (!read_uleb(p, unit_end, &p, &ext_len) || (size_t)(unit_end - p) < ext_len || !ext_len) {
          free(dirs); free(cu_files); return 0;
        }
        const unsigned char *ext_end = p + ext_len;
        uint8_t sub = *p++;
        if (sub == 1) { /* DW_LNE_end_sequence */
          uint32_t fidx = (version == 5)
            ? (file_num < ncu_files ? cu_files[file_num] : 0)
            : (file_num >= 1 && file_num <= ncu_files ? cu_files[file_num - 1] : 0);
          if (!add_row(db, addr, line > 0 ? (uint32_t)line : 0, fidx, 1)) {
            free(dirs); free(cu_files); return 0;
          }
          addr = 0; line = 1; file_num = 1;
        } else if (sub == 2) { /* DW_LNE_set_address */
          if (addr_size == 8 && (size_t)(ext_end - p) >= 8) addr = rd64(p);
          else if (addr_size == 4 && (size_t)(ext_end - p) >= 4) addr = rd32(p);
        }
        p = ext_end;
      } else if (op < opcode_base) {
        switch (op) {
          case 1: { /* DW_LNS_copy */
            uint32_t fidx = (version == 5)
              ? (file_num < ncu_files ? cu_files[file_num] : 0)
              : (file_num >= 1 && file_num <= ncu_files ? cu_files[file_num - 1] : 0);
            if (line > 0 && !add_row(db, addr, (uint32_t)line, fidx, 0)) {
              free(dirs); free(cu_files); return 0;
            }
            break;
          }
          case 2: { /* DW_LNS_advance_pc */
            uint64_t adv = 0;
            if (!read_uleb(p, unit_end, &p, &adv)) { free(dirs); free(cu_files); return 0; }
            addr += adv * min_insn_len;
            break;
          }
          case 3: { /* DW_LNS_advance_line */
            int64_t adv = 0;
            if (!read_sleb(p, unit_end, &p, &adv)) { free(dirs); free(cu_files); return 0; }
            line += adv;
            break;
          }
          case 4: { /* DW_LNS_set_file */
            if (!read_uleb(p, unit_end, &p, &file_num)) { free(dirs); free(cu_files); return 0; }
            break;
          }
          case 5: { /* DW_LNS_set_column */
            uint64_t col = 0;
            if (!read_uleb(p, unit_end, &p, &col)) { free(dirs); free(cu_files); return 0; }
            break;
          }
          case 8: { /* DW_LNS_const_add_pc */
            uint64_t adj = (uint64_t)(255 - opcode_base);
            addr += (adj / line_range) * min_insn_len;
            break;
          }
          case 9: { /* DW_LNS_fixed_advance_pc */
            if ((size_t)(unit_end - p) < 2) { free(dirs); free(cu_files); return 0; }
            addr += rd16(p);
            p += 2;
            break;
          }
          default: {
            uint8_t nargs = std_lengths[op - 1];
            for (uint8_t a = 0; a < nargs; ++a) {
              uint64_t skip = 0;
              if (!read_uleb(p, unit_end, &p, &skip)) { free(dirs); free(cu_files); return 0; }
            }
            break;
          }
        }
      } else {
        uint8_t adj = (uint8_t)(op - opcode_base);
        addr += (uint64_t)(adj / line_range) * min_insn_len;
        line += (int64_t)line_base + (int64_t)(adj % line_range);
        uint32_t fidx = (version == 5)
          ? (file_num < ncu_files ? cu_files[file_num] : 0)
          : (file_num >= 1 && file_num <= ncu_files ? cu_files[file_num - 1] : 0);
        if (line > 0 && !add_row(db, addr, (uint32_t)line, fidx, 0)) {
          free(dirs); free(cu_files); return 0;
        }
      }
    }
    free(dirs);
    free(cu_files);
    p = unit_end;
  }
  return 1;
}

/* ---- .debug_info: typed declarations ------------------------------- */

enum {
  DW_TAG_array_type = 0x01, DW_TAG_class_type = 0x02, DW_TAG_enumeration_type = 0x04,
  DW_TAG_formal_parameter = 0x05, DW_TAG_member = 0x0d, DW_TAG_pointer_type = 0x0f,
  DW_TAG_compile_unit = 0x11, DW_TAG_structure_type = 0x13, DW_TAG_subrange_type = 0x21,
  DW_TAG_subroutine_type = 0x15, DW_TAG_typedef = 0x16, DW_TAG_union_type = 0x17,
  DW_TAG_base_type = 0x24, DW_TAG_const_type = 0x26, DW_TAG_restrict_type = 0x37,
  DW_TAG_volatile_type = 0x35, DW_TAG_atomic_type = 0x47, DW_TAG_variable = 0x34,
  DW_TAG_subprogram = 0x2e, DW_TAG_lexical_block = 0x0b,
};
enum {
  DW_AT_location = 0x02, DW_AT_name = 0x03, DW_AT_byte_size = 0x0b,
  DW_AT_bit_offset = 0x0c, DW_AT_bit_size = 0x0d, DW_AT_high_pc = 0x12,
  DW_AT_low_pc = 0x11, DW_AT_upper_bound = 0x2f, DW_AT_count = 0x37,
  DW_AT_data_member_location = 0x38, DW_AT_declaration = 0x3c,
  DW_AT_encoding = 0x3e, DW_AT_type = 0x49, DW_AT_data_bit_offset = 0x6b,
  DW_AT_linkage_name = 0x6e, DW_AT_specification = 0x47,
  DW_AT_abstract_origin = 0x31, DW_AT_MIPS_linkage_name = 0x2007,
  DW_AT_str_offsets_base = 0x72, DW_AT_addr_base = 0x73,
  DW_AT_loclists_base = 0x8c, DW_AT_frame_base = 0x40,
};
enum {
  DW_FORM_addr = 0x01, DW_FORM_block2 = 0x03, DW_FORM_block4 = 0x04,
  DW_FORM_data2 = 0x05, DW_FORM_data4 = 0x06, DW_FORM_data8 = 0x07,
  DW_FORM_string = 0x08, DW_FORM_block = 0x09, DW_FORM_block1 = 0x0a,
  DW_FORM_data1 = 0x0b, DW_FORM_flag = 0x0c, DW_FORM_sdata = 0x0d,
  DW_FORM_strp = 0x0e, DW_FORM_udata = 0x0f, DW_FORM_ref_addr = 0x10,
  DW_FORM_ref1 = 0x11, DW_FORM_ref2 = 0x12, DW_FORM_ref4 = 0x13,
  DW_FORM_ref8 = 0x14, DW_FORM_ref_udata = 0x15, DW_FORM_indirect = 0x16,
  DW_FORM_sec_offset = 0x17, DW_FORM_exprloc = 0x18, DW_FORM_flag_present = 0x19,
  DW_FORM_strx = 0x1a, DW_FORM_addrx = 0x1b, DW_FORM_ref_sup4 = 0x1c,
  DW_FORM_strp_sup = 0x1d, DW_FORM_data16 = 0x1e, DW_FORM_line_strp = 0x1f,
  DW_FORM_ref_sig8 = 0x20, DW_FORM_implicit_const = 0x21,
  DW_FORM_loclistx = 0x22, DW_FORM_rnglistx = 0x23,
  DW_FORM_strx1 = 0x25, DW_FORM_strx2 = 0x26, DW_FORM_strx3 = 0x27,
  DW_FORM_strx4 = 0x28, DW_FORM_addrx1 = 0x29, DW_FORM_addrx2 = 0x2a,
  DW_FORM_addrx3 = 0x2b, DW_FORM_addrx4 = 0x2c,
};

typedef struct {
  uint64_t off;      /* absolute .debug_info offset of this DIE */
  uint64_t parent;   /* index of the parent DIE, or UINT64_MAX */
  uint16_t tag;
  const char *name, *linkage_name;
  uint64_t type_target; /* absolute DIE offset, zero when absent */
  uint64_t spec_target, origin_target;
  uint64_t low_pc, high_pc, byte_size;
  uint64_t bit_size, bit_offset, data_bit_offset, data_member_location;
  uint64_t encoding, count, upper_bound;
  uint64_t location_list;
  uint64_t location_listx;
  size_t cu_root;
  uint64_t cu_loclists_base, cu_addr_base, cu_low_pc;
  const unsigned char *location_expr;
  uint16_t location_len;
  const unsigned char *frame_base_expr;
  uint16_t frame_base_len;
  unsigned addr_size;
  unsigned has_low_pc:1, has_high_pc:1, has_byte_size:1, has_bit_size:1;
  unsigned has_bit_offset:1, has_data_bit_offset:1, has_data_member_location:1;
  unsigned has_encoding:1, has_count:1, has_upper_bound:1;
  unsigned has_location_list:1, has_location_listx:1, location_v5:1,
           has_location_expr:1, has_frame_base_expr:1, has_declaration:1;
} Die;

typedef struct {
  Die *v;
  size_t n, cap;
  /* Per-DIE child adjacency (parent index -> linked list of children) so
   * type resolution never rescans the whole DIE array per aggregate. */
  uint32_t *child_head, *child_next;
} Dies;

static int build_child_index(Dies *dies) {
  free(dies->child_head);
  free(dies->child_next);
  dies->child_head = NULL;
  dies->child_next = NULL;
  if (!dies->n) return 1;
  uint32_t *head = malloc(dies->n * sizeof *head);
  uint32_t *next = malloc(dies->n * sizeof *next);
  if (!head || !next) { free(head); free(next); return 0; }
  for (size_t i = 0; i < dies->n; ++i) head[i] = UINT32_MAX;
  next[0] = UINT32_MAX;
  for (size_t i = 1; i < dies->n; ++i) {
    uint64_t parent = dies->v[i].parent;
    next[i] = UINT32_MAX;
    if (parent >= dies->n) continue;
    next[i] = head[parent];
    head[parent] = (uint32_t)i;
  }
  dies->child_head = head;
  dies->child_next = next;
  return 1;
}

static void free_child_index(Dies *dies) {
  free(dies->child_head);
  free(dies->child_next);
  dies->child_head = NULL;
  dies->child_next = NULL;
}

typedef struct {
  uint64_t code, tag;
  unsigned nattrs;
  int children;
  uint64_t attr[24], form[24];
  int64_t implicit[24]; /* DW_FORM_implicit_const payloads (abbrev-owned) */
} Abbrev;
typedef struct { Abbrev *v; size_t n, cap; } Abbrevs;

typedef struct { const unsigned char *p, *end; unsigned addr_size; } DwarfReader;
typedef struct {
  const unsigned char *str; size_t str_size;
  const unsigned char *line_str; size_t line_str_size;
  /* DWARF5 index forms: .debug_str_offsets/.debug_addr plus the bases that
   * DW_AT_str_offsets_base / DW_AT_addr_base publish on the CU DIE. */
  const unsigned char *str_offsets; size_t str_offsets_size;
  const unsigned char *addr; size_t addr_len;
  uint64_t str_offsets_base, addr_base;
  uint64_t loclists_base;
  uint64_t cu_low_pc;
} DwarfStrings;
typedef struct {
  uint64_t u;
  const char *s;
  const unsigned char *block;
  uint64_t len;
  unsigned is_block;
} FormValue;

static int form_is_strx(uint64_t form) {
  return form == 0x1a || (form >= 0x25 && form <= 0x28);
}
static int form_is_addrx(uint64_t form) {
  return form == 0x1b || (form >= 0x29 && form <= 0x2c);
}
static const char *resolve_strx(const DwarfStrings *strings, uint64_t index) {
  if (!strings->str_offsets || !strings->str) return "";
  size_t at = (size_t)strings->str_offsets_base + (size_t)index * 4u;
  if (index > SIZE_MAX / 4u || at + 4u > strings->str_offsets_size) return "";
  uint32_t off = rd32(strings->str_offsets + at);
  return off < strings->str_size ? (const char *)strings->str + off : "";
}
static int debug_addr_at(const ElfDbg *db, uint64_t base, uint64_t index,
                         uint64_t *out) {
  /* DWARF32, version 5, 64-bit addresses and no segment selector. */
  if (!db->debug_addr || base < 8 || base > db->debug_addr_sz) return 0;
  const unsigned char *head = db->debug_addr + base - 8;
  uint32_t length = rd32(head);
  uint64_t available = db->debug_addr_sz - (base - 4);
  if (length == UINT32_MAX || length < 4 || length > available ||
      rd16(head + 4) != 5 || head[6] != 8 || head[7] != 0 ||
      index >= (length - 4) / 8u) return 0;
  *out = rd64(db->debug_addr + base + index * 8u);
  return 1;
}
static uint64_t resolve_addrx(const DwarfStrings *strings, uint64_t index,
                              unsigned addr_size) {
  if (!strings->addr || (addr_size != 4 && addr_size != 8)) return 0;
  size_t at = (size_t)strings->addr_base + (size_t)index * addr_size;
  if (index > SIZE_MAX / addr_size || at + addr_size > strings->addr_len) return 0;
  return addr_size == 8 ? rd64(strings->addr + at) : rd32(strings->addr + at);
}

static int dw_take(DwarfReader *r, size_t n, const unsigned char **out) {
  if (n > (size_t)(r->end - r->p)) return 0;
  *out = r->p;
  r->p += n;
  return 1;
}

static int dwarf_form(DwarfReader *r, uint64_t form, const DwarfStrings *strings,
                      FormValue *out) {
  const unsigned char *p = NULL;
  memset(out, 0, sizeof *out);
  switch (form) {
  case DW_FORM_addr:
    if (!dw_take(r, r->addr_size, &p)) return 0;
    out->u = r->addr_size == 8 ? rd64(p) : r->addr_size == 4 ? rd32(p) : 0;
    return r->addr_size == 8 || r->addr_size == 4;
  case DW_FORM_data1: case DW_FORM_flag:
    if (!dw_take(r, 1, &p)) return 0;
    out->u = p[0]; return 1;
  case DW_FORM_data2:
    if (!dw_take(r, 2, &p)) return 0;
    out->u = rd16(p); return 1;
  case DW_FORM_data4: case DW_FORM_sec_offset: case DW_FORM_ref_sup4:
    if (!dw_take(r, 4, &p)) return 0;
    out->u = rd32(p); return 1;
  case DW_FORM_data8: case DW_FORM_ref_sig8:
    if (!dw_take(r, 8, &p)) return 0;
    out->u = rd64(p); return 1;
  case DW_FORM_data16:
    if (!dw_take(r, 16, &p)) return 0;
    out->block = p; out->len = 16; out->is_block = 1; return 1;
  case DW_FORM_sdata: {
    int64_t v;
    if (!read_sleb(r->p, r->end, &r->p, &v)) return 0;
    out->u = (uint64_t)v; return 1;
  }
  case DW_FORM_udata:
    return read_uleb(r->p, r->end, &r->p, &out->u);
  case DW_FORM_string: {
    const unsigned char *next;
    out->s = read_cstr(r->p, r->end, &next);
    if (!out->s) return 0;
    r->p = next; return 1;
  }
  case DW_FORM_strp:
    if (!dw_take(r, 4, &p)) return 0;
    out->u = rd32(p);
    out->s = strings->str && out->u < strings->str_size
                 ? (const char *)strings->str + out->u : "";
    return 1;
  case DW_FORM_line_strp:
    if (!dw_take(r, 4, &p)) return 0;
    out->u = rd32(p);
    out->s = strings->line_str && out->u < strings->line_str_size
                 ? (const char *)strings->line_str + out->u : "";
    return 1;
  case DW_FORM_block: case DW_FORM_exprloc: {
    uint64_t n;
    if (!read_uleb(r->p, r->end, &r->p, &n) || n > (uint64_t)(r->end - r->p) ||
        !dw_take(r, (size_t)n, &p)) return 0;
    out->block = p; out->len = n; out->is_block = 1; return 1;
  }
  case DW_FORM_block1: case DW_FORM_block2: case DW_FORM_block4: {
    size_t h = form == DW_FORM_block1 ? 1 : form == DW_FORM_block2 ? 2 : 4;
    if (!dw_take(r, h, &p)) return 0;
    uint64_t n = h == 1 ? p[0] : h == 2 ? rd16(p) : rd32(p);
    if (n > (uint64_t)(r->end - r->p) || !dw_take(r, (size_t)n, &p)) return 0;
    out->block = p; out->len = n; out->is_block = 1; return 1;
  }
  case DW_FORM_ref1: case DW_FORM_ref2: case DW_FORM_ref4: case DW_FORM_ref8:
  case DW_FORM_ref_udata: {
    size_t h = form == DW_FORM_ref1 ? 1 : form == DW_FORM_ref2 ? 2 :
               form == DW_FORM_ref4 ? 4 : form == DW_FORM_ref8 ? 8 : 0;
    if (h) {
      if (!dw_take(r, h, &p)) return 0;
      out->u = h == 1 ? p[0] : h == 2 ? rd16(p) : h == 4 ? rd32(p) : rd64(p);
    } else if (!read_uleb(r->p, r->end, &r->p, &out->u)) return 0;
    return 1;
  }
  case DW_FORM_ref_addr:
    if (!dw_take(r, 4, &p)) return 0;
    out->u = rd32(p); return 1;
  case DW_FORM_indirect: {
    uint64_t actual;
    if (!read_uleb(r->p, r->end, &r->p, &actual)) return 0;
    return dwarf_form(r, actual, strings, out);
  }
  case DW_FORM_strx: case DW_FORM_addrx:
    if (!read_uleb(r->p, r->end, &r->p, &out->u)) return 0;
    return 1;
  case DW_FORM_strx1: case DW_FORM_addrx1:
    if (!dw_take(r, 1, &p)) return 0;
    out->u = p[0]; return 1;
  case DW_FORM_strx2: case DW_FORM_addrx2:
    if (!dw_take(r, 2, &p)) return 0;
    out->u = rd16(p); return 1;
  case DW_FORM_strx3: case DW_FORM_addrx3:
    if (!dw_take(r, 3, &p)) return 0;
    out->u = (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16; return 1;
  case DW_FORM_strx4: case DW_FORM_addrx4:
    if (!dw_take(r, 4, &p)) return 0;
    out->u = rd32(p); return 1;
  case DW_FORM_loclistx: case DW_FORM_rnglistx:
    return read_uleb(r->p, r->end, &r->p, &out->u);
  case DW_FORM_flag_present:
    out->u = 1; return 1;
  case DW_FORM_implicit_const:
    out->u = 0; return 1; /* the value lives in the abbreviation table */
  default:
    return 0; /* DWARF5 index forms never appear in the admitted v2-v4 units */
  }
}

static int parse_abbrevs(const unsigned char *p, const unsigned char *end, Abbrevs *out) {
  for (;;) {
    uint64_t code;
    if (!read_uleb(p, end, &p, &code)) return 0;
    if (!code) return 1;
    Abbrev a = {.code = code};
    if (!read_uleb(p, end, &p, &a.tag)) return 0;
    if (p >= end) return 0;
    a.children = *p++;
    for (;;) {
      uint64_t attr, form;
      if (!read_uleb(p, end, &p, &attr) || !read_uleb(p, end, &p, &form)) return 0;
      if (!attr && !form) break;
      if (a.nattrs == sizeof a.attr / sizeof *a.attr) return 0;
      a.attr[a.nattrs] = attr;
      a.form[a.nattrs] = form;
      if (form == DW_FORM_implicit_const) {
        if (!read_sleb(p, end, &p, &a.implicit[a.nattrs])) return 0;
      }
      ++a.nattrs;
    }
    if (!grow_buf((void **)&out->v, &out->cap, out->n + 1, sizeof *out->v)) return 0;
    out->v[out->n++] = a;
  }
}

static const Abbrev *find_abbrev(const Abbrevs *a, uint64_t code) {
  for (size_t i = 0; i < a->n; ++i) if (a->v[i].code == code) return &a->v[i];
  return NULL;
}

static int add_die(Dies *dies, Die d) {
  if (!grow_buf((void **)&dies->v, &dies->cap, dies->n + 1, sizeof *dies->v)) return 0;
  dies->v[dies->n++] = d;
  return 1;
}

static const Die *die_at(const Dies *dies, uint64_t off) {
  size_t lo = 0, hi = dies->n;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (dies->v[mid].off < off) lo = mid + 1;
    else hi = mid;
  }
  return lo < dies->n && dies->v[lo].off == off ? &dies->v[lo] : NULL;
}
static size_t die_index_at(const Dies *dies, uint64_t off) {
  size_t lo = 0, hi = dies->n;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (dies->v[mid].off < off) lo = mid + 1;
    else hi = mid;
  }
  return lo < dies->n && dies->v[lo].off == off ? lo : SIZE_MAX;
}

static int collect_dies(Dies *dies, const unsigned char *info, size_t size,
                        const unsigned char *abbrev, size_t abbrev_size,
                        const DwarfStrings *strings) {
  size_t pos = 0;
  while (pos + 11 <= size) {
    const size_t cu_base = pos;
    uint32_t unit_len = rd32(info + pos);
    pos += 4;
    if (unit_len == 0xffffffffu || unit_len > size - pos) return 0; /* no DWARF64 */
    const size_t unit_end = pos + unit_len;
    uint16_t version = rd16(info + pos); pos += 2;
    uint32_t abbrev_off = 0;
    unsigned addr_size = 8;
    if (version >= 5) {
      /* DWARF5: unit_type, address_size, abbrev offset, then unit-type data. */
      if (pos + 2 > unit_end) { pos = unit_end; continue; }
      unsigned unit_type = info[pos++];
      addr_size = info[pos++];
      if (pos + 4 > unit_end) { pos = unit_end; continue; }
      abbrev_off = rd32(info + pos); pos += 4;
      if (unit_type == 2 || unit_type == 6) pos += 16;      /* type unit */
      else if (unit_type == 4 || unit_type == 5) pos += 8;  /* skeleton/split */
      else if (unit_type != 1 && unit_type != 3) { pos = unit_end; continue; }
    } else {
      abbrev_off = rd32(info + pos); pos += 4;
      if (version >= 2 && pos < unit_end) addr_size = info[pos++];
    }
    if (version < 2 || version > 5 || (addr_size != 4 && addr_size != 8) ||
        abbrev_off >= abbrev_size || pos > unit_end) {
      pos = unit_end;
      continue;
    }
    Abbrevs table = {0};
    if (!parse_abbrevs(abbrev + abbrev_off, abbrev + abbrev_size, &table)) {
      free(table.v);
      return 0;
    }
    /* Abbrev codes are small and dense in practice; a direct map removes the
     * per-DIE linear scan over the table. */
    const Abbrev **by_code = NULL;
    uint64_t max_code = 0;
    for (size_t ai = 0; ai < table.n; ++ai)
      if (table.v[ai].code > max_code) max_code = table.v[ai].code;
    if (max_code && max_code <= 65535u) {
      by_code = calloc((size_t)max_code + 1u, sizeof *by_code);
      for (size_t ai = 0; by_code && ai < table.n; ++ai)
        if (!by_code[table.v[ai].code]) by_code[table.v[ai].code] = &table.v[ai];
    }
    DwarfStrings cu_strings = *strings;
    /* DW_AT_str_offsets_base/addr_base come after other strx/addrx attributes
     * on the CU DIE, so scan that DIE once just to publish the bases. */
    {
      DwarfReader pr = {info + pos, info + unit_end, addr_size};
      uint64_t code2 = 0, low_pc_index = 0;
      int low_pc_is_index = 0;
      if (read_uleb(pr.p, pr.end, &pr.p, &code2)) {
        const Abbrev *a2 = (by_code && code2 <= max_code) ? by_code[code2]
                                                         : find_abbrev(&table, code2);
        for (unsigned i2 = 0; a2 && i2 < a2->nattrs; ++i2) {
          FormValue fv2;
          if (a2->form[i2] == DW_FORM_implicit_const) continue;
          if (!dwarf_form(&pr, a2->form[i2], &cu_strings, &fv2)) break;
          if (a2->attr[i2] == DW_AT_str_offsets_base) cu_strings.str_offsets_base = fv2.u;
          else if (a2->attr[i2] == DW_AT_addr_base) cu_strings.addr_base = fv2.u;
          else if (a2->attr[i2] == DW_AT_loclists_base) cu_strings.loclists_base = fv2.u;
          else if (a2->attr[i2] == DW_AT_low_pc) {
            if (form_is_addrx(a2->form[i2])) { low_pc_index = fv2.u; low_pc_is_index = 1; }
            else cu_strings.cu_low_pc = fv2.u;
          }
        }
        if (low_pc_is_index)
          cu_strings.cu_low_pc = resolve_addrx(&cu_strings, low_pc_index, addr_size);
      }
    }
    const size_t cu_root = dies->n;
    uint64_t parent = UINT64_MAX;
    uint64_t depth = 0;
    while (pos < unit_end) {
      const uint64_t die_off = pos;
      uint64_t code;
      const unsigned char *after_code;
      if (!read_uleb(info + pos, info + unit_end, &after_code, &code)) {
        free(by_code); free(table.v); return 0;
      }
      pos = (size_t)(after_code - info);
      if (!code) {
        if (depth) { --depth; parent = dies->v[parent].parent; }
        else break;
        continue;
      }
      const Abbrev *a = (by_code && code <= max_code) ? by_code[code]
                                                     : find_abbrev(&table, code);
      if (!a) { free(by_code); free(table.v); return 0; }
      Die d = {.off = die_off, .parent = parent, .tag = (uint16_t)a->tag,
               .addr_size = addr_size, .cu_root = cu_root};
      if (dies->n == cu_root) {
        d.cu_loclists_base = cu_strings.loclists_base;
        d.cu_addr_base = cu_strings.addr_base;
        d.cu_low_pc = cu_strings.cu_low_pc;
      }
      DwarfReader r = {info + pos, info + unit_end, addr_size};
      for (unsigned i = 0; i < a->nattrs; ++i) {
        FormValue fv;
        if (a->form[i] == DW_FORM_implicit_const) {
          memset(&fv, 0, sizeof fv);
          fv.u = (uint64_t)a->implicit[i];
        } else if (!dwarf_form(&r, a->form[i], &cu_strings, &fv)) {
          free(by_code); free(table.v); return 0;
        }
        if (form_is_strx(a->form[i])) fv.s = resolve_strx(&cu_strings, fv.u);
        else if (form_is_addrx(a->form[i])) fv.u = resolve_addrx(&cu_strings, fv.u, addr_size);
        switch (a->attr[i]) {
        case DW_AT_name: d.name = fv.s; break;
        case DW_AT_linkage_name: case DW_AT_MIPS_linkage_name: d.linkage_name = fv.s; break;
        case DW_AT_type:
          d.type_target = a->form[i] == DW_FORM_ref_addr ? fv.u : cu_base + fv.u;
          break;
        case DW_AT_specification: d.spec_target = cu_base + fv.u; break;
        case DW_AT_abstract_origin: d.origin_target = cu_base + fv.u; break;
        case DW_AT_low_pc: d.low_pc = fv.u; d.has_low_pc = 1; break;
        case DW_AT_high_pc:
          d.high_pc = fv.u;
          d.has_high_pc = 1;
          break;
        case DW_AT_byte_size: d.byte_size = fv.u; d.has_byte_size = 1; break;
        case DW_AT_bit_size: d.bit_size = fv.u; d.has_bit_size = 1; break;
        case DW_AT_bit_offset: d.bit_offset = fv.u; d.has_bit_offset = 1; break;
        case DW_AT_data_bit_offset: d.data_bit_offset = fv.u; d.has_data_bit_offset = 1; break;
        case DW_AT_data_member_location:
          if (fv.is_block) {
            uint64_t add = 0;
            if (fv.len && fv.block[0] == 0x23) {
              const unsigned char *next;
              if (read_uleb(fv.block + 1, fv.block + fv.len, &next, &add)) {
                d.data_member_location = add; d.has_data_member_location = 1;
              }
            }
          } else { d.data_member_location = fv.u; d.has_data_member_location = 1; }
          break;
        case DW_AT_encoding: d.encoding = fv.u; d.has_encoding = 1; break;
        case DW_AT_count: d.count = fv.u; d.has_count = 1; break;
        case DW_AT_upper_bound: d.upper_bound = fv.u; d.has_upper_bound = 1; break;
        case DW_AT_declaration: d.has_declaration = 1; break;
        case DW_AT_frame_base:
          if (fv.is_block) {
            d.frame_base_expr = fv.block; d.frame_base_len = (uint16_t)fv.len;
            d.has_frame_base_expr = 1;
          }
          break;
        case DW_AT_location:
          if (fv.is_block) {
            d.location_expr = fv.block; d.location_len = (uint16_t)fv.len;
            d.has_location_expr = 1;
          } else if (a->form[i] == DW_FORM_loclistx) {
            d.location_listx = fv.u; d.has_location_listx = 1;
          } else {
            d.location_list = fv.u; d.has_location_list = 1;
            d.location_v5 = version >= 5;
          }
          break;
        default: break;
        }
      }
      pos = (size_t)(r.p - info);
      if (!add_die(dies, d)) { free(by_code); free(table.v); return 0; }
      if (a->children) { parent = dies->n - 1; ++depth; }
    }
    free(by_code);
    free(table.v);
    pos = unit_end;
  }
  return 1;
}

typedef struct { unsigned char state; AirReflectType type; } TypeMemo;

/* Owns every heap object reachable from a TypeMemo entry. Entries share
 * sub-objects through shallow copies (a typedef memo copies its target's
 * pointers), so ownership cannot be attached to individual memo slots: each
 * allocation is registered exactly once here and released once at the end. */
typedef struct {
  void **items;
  size_t n, cap;
} TypeArena;

static int type_arena_track(TypeArena *ar, void *ptr) {
  if (!ptr) return 0;
  if (ar->n == ar->cap) {
    size_t ncap = ar->cap ? ar->cap * 2u : 64u;
    if (ncap <= ar->cap) return 0;
    void **grown = (void **)realloc(ar->items, ncap * sizeof *grown);
    if (!grown) return 0;
    ar->items = grown;
    ar->cap = ncap;
  }
  ar->items[ar->n++] = ptr;
  return 1;
}

static void type_arena_release(TypeArena *ar) {
  for (size_t i = 0; i < ar->n; i++) free(ar->items[i]);
  free(ar->items);
  memset(ar, 0, sizeof *ar);
}

static AirReflectType *copy_type(const AirReflectType *t) {
  AirReflectType *c = calloc(1, sizeof *c);
  if (c) *c = *t;
  return c;
}

static uint64_t die_array_count(const Dies *dies, size_t idx) {
  uint64_t count = 1;
  for (uint32_t ci = dies->child_head ? dies->child_head[idx] : UINT32_MAX;
       ci != UINT32_MAX; ci = dies->child_next[ci]) {
    const Die *d = &dies->v[ci];
    if (d->tag != DW_TAG_subrange_type) continue;
    uint64_t n = d->has_count ? d->count : d->has_upper_bound ? d->upper_bound + 1 : 1;
    if (!n) n = 1;
    if (count > UINT64_MAX / n) return 0;
    count *= n;
  }
  return count;
}

static int resolve_type(const Dies *dies, TypeMemo *memo, TypeArena *ar,
                        size_t idx, unsigned depth, AirReflectType *out);

static int resolve_type_at(const Dies *dies, TypeMemo *memo, TypeArena *ar,
                           uint64_t target, unsigned depth, AirReflectType *out) {
  size_t idx = die_index_at(dies, target);
  return idx != SIZE_MAX && resolve_type(dies, memo, ar, idx, depth, out);
}

static unsigned pow2_floor(unsigned n) {
  unsigned a = 1;
  while (a <= n / 2) a <<= 1;
  return n ? a : 1;
}

static int resolve_type(const Dies *dies, TypeMemo *memo, TypeArena *ar,
                        size_t idx, unsigned depth, AirReflectType *out) {
  if (!out || idx >= dies->n || depth > 32) return 0;
  if (memo[idx].state == 2) { *out = memo[idx].type; return 1; }
  if (memo[idx].state == 1) {
    /* A by-value cycle is not a valid type; keep the walk total. */
    memset(out, 0, sizeof *out);
    out->align = 1;
    return 1;
  }
  memo[idx].state = 1;
  const Die *d = &dies->v[idx];
  int ok = 1;
  memset(out, 0, sizeof *out);
  out->align = out->natural_align = 1;
  switch (d->tag) {
  case DW_TAG_base_type: {
    out->kind = AIR_REFLECT_INTEGER;
    out->size = d->has_byte_size && d->byte_size <= 0xffffffffu ? (unsigned)d->byte_size : 0;
    out->align = out->natural_align = pow2_floor(out->size);
    out->bits = out->size * 8;
    out->storage = AIR_STORAGE_UNSUPPORTED;
    if (d->has_encoding) switch (d->encoding) {
    case 0x01: /* address */
      out->kind = AIR_REFLECT_POINTER; out->storage = AIR_STORAGE_POINTER;
      out->size = out->align = out->natural_align = 8; out->bits = 64;
      break;
    case 0x02: out->kind = AIR_REFLECT_BOOL; break;
    case 0x03: out->kind = AIR_REFLECT_COMPLEX; break;
    case 0x04: out->kind = AIR_REFLECT_FLOAT; out->storage = AIR_STORAGE_FLOAT; break;
    case 0x05: case 0x06: {
      AirIntegerStorage s;
      if (air_query_integer_storage(AIR_STORAGE_SIGNED_INTEGER, out->bits, out->size, out->align, &s))
        out->storage = s.kind;
      break;
    }
    case 0x07: case 0x08: {
      AirIntegerStorage s;
      out->flags |= AIR_REFLECT_UNSIGNED;
      if (air_query_integer_storage(AIR_STORAGE_UNSIGNED_INTEGER, out->bits, out->size, out->align, &s))
        out->storage = s.kind;
      break;
    }
    default: break;
    }
    break;
  }
  case DW_TAG_pointer_type: {
    unsigned n = 1;
    for (uint64_t target = d->type_target; target && n < 255;) {
      const Die *next = die_at(dies, target);
      if (!next || next->tag != DW_TAG_pointer_type) break;
      ++n;
      target = next->type_target;
    }
    AirReflectType *chain = NULL;
    for (unsigned i = 0; i < n; ++i) {
      AirReflectType *p = calloc(1, sizeof *p);
      if (!p || !type_arena_track(ar, p)) { free(p); ok = 0; break; }
      p->kind = AIR_REFLECT_POINTER;
      p->storage = AIR_STORAGE_POINTER;
      p->size = d->addr_size ? d->addr_size : 8;
      p->align = p->natural_align = 8;
      p->bits = p->size * 8;
      p->element = chain;
      chain = p;
    }
    if (ok && chain) *out = *chain;
    break;
  }
  case DW_TAG_array_type: {
    AirReflectType element;
    if (!d->type_target ||
        !resolve_type_at(dies, memo, ar, d->type_target, depth + 1, &element)) {
      ok = 0; break;
    }
    uint64_t count = die_array_count(dies, idx);
    AirReflectType *copy = copy_type(&element);
    if (!copy || !type_arena_track(ar, copy)) { free(copy); ok = 0; break; }
    out->kind = AIR_REFLECT_ARRAY;
    out->storage = AIR_STORAGE_AGGREGATE;
    out->element = copy;
    out->count = (size_t)count;
    out->stride = element.size;
    out->align = element.align;
    out->natural_align = element.natural_align;
    out->flags = element.flags & AIR_REFLECT_PACKED;
    if (count && element.size && count <= 0xffffffffu / element.size) {
      out->size = (unsigned)(count * element.size);
      out->bits = out->size * 8;
    } else {
      out->flags |= AIR_REFLECT_INCOMPLETE | AIR_REFLECT_FLEXIBLE;
    }
    break;
  }
  case DW_TAG_structure_type: case DW_TAG_class_type: case DW_TAG_union_type: {
    const int is_union = d->tag == DW_TAG_union_type;
    out->kind = is_union ? AIR_REFLECT_UNION : AIR_REFLECT_STRUCT;
    out->storage = AIR_STORAGE_AGGREGATE;
    out->size = d->has_byte_size && d->byte_size <= 0xffffffffu ? (unsigned)d->byte_size : 0;
    out->bits = out->size * 8;
    AirReflectField *fields = NULL;
    size_t n = 0, cap = 0;
    unsigned max_align = 1, packed = 0;
    for (uint32_t ci = dies->child_head ? dies->child_head[idx] : UINT32_MAX;
         ci != UINT32_MAX; ci = dies->child_next[ci]) {
      const Die *m = &dies->v[ci];
      if (m->tag != DW_TAG_member) continue;
      AirReflectType mt;
      if (!m->type_target ||
          !resolve_type_at(dies, memo, ar, m->type_target, depth + 1, &mt))
        continue;
      if (!grow_buf((void **)&fields, &cap, n + 1, sizeof *fields)) { ok = 0; break; }
      AirReflectField f = {.name = m->name, .type = mt,
                           .offset = m->has_data_member_location ? m->data_member_location : 0};
      if (m->has_data_bit_offset) {
        f.bit_offset = (unsigned)m->data_bit_offset;
        f.bit_width = m->has_bit_size ? (unsigned)m->bit_size : 0;
        f.flags |= AIR_REFLECT_FIELD_BITFIELD;
      } else if (m->has_bit_size || m->has_bit_offset) {
        uint64_t unit = (m->has_byte_size ? m->byte_size : mt.size) * 8;
        uint64_t width = m->has_bit_size ? m->bit_size : 0;
        uint64_t msb = m->has_bit_offset ? m->bit_offset : 0;
        f.bit_width = (unsigned)width;
        f.bit_offset = unit >= msb + width ? (unsigned)(unit - msb - width) : 0;
        f.flags |= AIR_REFLECT_FIELD_BITFIELD;
      }
      if (mt.align && f.offset % mt.align) packed = 1;
      if (mt.align > max_align) max_align = mt.align;
      fields[n++] = f;
    }
    if (fields && !type_arena_track(ar, fields)) {
      free(fields);
      fields = NULL;
      ok = 0;
      break;
    }
    out->fields = fields;
    out->nfields = (unsigned)n;
    out->natural_align = max_align;
    if (out->size % max_align) packed = 1;
    out->align = packed ? 1 : max_align;
    if (packed) out->flags |= AIR_REFLECT_PACKED;
    if (!out->size && !n) out->flags |= AIR_REFLECT_INCOMPLETE;
    break;
  }
  case DW_TAG_enumeration_type:
    out->kind = AIR_REFLECT_ENUM;
    out->size = d->has_byte_size && d->byte_size <= 0xffffffffu ? (unsigned)d->byte_size : 0;
    out->align = out->natural_align = pow2_floor(out->size);
    out->bits = out->size * 8;
    break;
  case DW_TAG_typedef: case DW_TAG_const_type: case DW_TAG_volatile_type:
  case DW_TAG_restrict_type: case DW_TAG_atomic_type:
    if (!d->type_target ||
        !resolve_type_at(dies, memo, ar, d->type_target, depth + 1, out)) ok = 0;
    break;
  case DW_TAG_subroutine_type:
    out->kind = AIR_REFLECT_FUNCTION;
    out->storage = AIR_STORAGE_POINTER;
    break;
  default:
    ok = 0;
    break;
  }
  if (ok) { memo[idx].type = *out; memo[idx].state = 2; }
  else memo[idx].state = 0;
  return ok;
}

/* The DWARF declaration may live on an abstract origin or specification. */
static const Die *decl_die(const Dies *dies, const Die *d, unsigned depth) {
  while (d && depth++ < 8) {
    if (d->name || d->type_target) return d;
    uint64_t next = d->spec_target ? d->spec_target : d->origin_target;
    d = next ? die_at(dies, next) : NULL;
  }
  return d;
}

static const char *type_name(const Dies *dies, const Die *d, unsigned depth) {
  if (!d || depth > 32) return "";
  if ((d->tag == DW_TAG_base_type || d->tag == DW_TAG_typedef ||
       d->tag == DW_TAG_structure_type || d->tag == DW_TAG_class_type ||
       d->tag == DW_TAG_union_type || d->tag == DW_TAG_enumeration_type) && d->name)
    return d->name;
  if (d->type_target) {
    const Die *next = die_at(dies, d->type_target);
    if (next) {
      const char *name = type_name(dies, next, depth + 1);
      if (*name) return name;
    }
  }
  return d->name ? d->name : "";
}

static unsigned pointer_stars(const Dies *dies, const Die *d, unsigned depth) {
  if (!d || depth > 32) return 0;
  if (d->tag == DW_TAG_pointer_type) {
    const Die *next = d->type_target ? die_at(dies, d->type_target) : NULL;
    return 1 + pointer_stars(dies, next, depth + 1);
  }
  if (d->tag == DW_TAG_array_type || d->tag == DW_TAG_typedef ||
      d->tag == DW_TAG_const_type || d->tag == DW_TAG_volatile_type ||
      d->tag == DW_TAG_restrict_type || d->tag == DW_TAG_atomic_type) {
    const Die *next = d->type_target ? die_at(dies, d->type_target) : NULL;
    return pointer_stars(dies, next, depth + 1);
  }
  return 0;
}

static uint64_t total_elements(const Dies *dies, const Die *d, unsigned depth) {
  if (!d || depth > 32) return 0;
  if (d->tag == DW_TAG_array_type) {
    uint64_t count = die_array_count(dies, die_index_at(dies, d->off));
    const Die *next = d->type_target ? die_at(dies, d->type_target) : NULL;
    uint64_t rest = total_elements(dies, next, depth + 1);
    if (!count || !rest || count > UINT64_MAX / rest) return 0;
    return count * rest;
  }
  if (d->tag == DW_TAG_typedef || d->tag == DW_TAG_const_type ||
      d->tag == DW_TAG_volatile_type || d->tag == DW_TAG_restrict_type ||
      d->tag == DW_TAG_atomic_type) {
    const Die *next = d->type_target ? die_at(dies, d->type_target) : NULL;
    return total_elements(dies, next, depth + 1);
  }
  return 1;
}

static void location_expression(const unsigned char *expr, size_t len,
                                ElfDbgLocalLoc *out) {
  *out = (ElfDbgLocalLoc){0};
  int have = 0;
  for (size_t i = 0; i < len;) {
    const unsigned op = expr[i++];
    if (op >= 0x50 && op <= 0x6f) { /* DW_OP_regN */
      if (!have) { out->kind = ELF_LOC_REGISTER; out->reg = (int16_t)(op - 0x50); have = 1; }
    } else if (op >= 0x70 && op <= 0x8f) { /* DW_OP_bregN */
      int64_t off;
      const unsigned char *next;
      if (!read_sleb(expr + i, expr + len, &next, &off)) return;
      i = (size_t)(next - expr);
      if (!have) { out->kind = ELF_LOC_BREG; out->reg = (int16_t)(op - 0x70); out->offset = off; have = 1; }
    } else if (op == 0x91) { /* DW_OP_fbreg */
      int64_t off;
      const unsigned char *next;
      if (!read_sleb(expr + i, expr + len, &next, &off)) return;
      i = (size_t)(next - expr);
      if (!have) { out->kind = ELF_LOC_FBREG; out->offset = off; have = 1; }
    } else if (op == 0x23) { /* DW_OP_plus_uconst */
      uint64_t add;
      const unsigned char *next;
      if (!read_uleb(expr + i, expr + len, &next, &add)) return;
      i = (size_t)(next - expr);
      if (have && out->kind != ELF_LOC_REGISTER) out->offset += (int64_t)add;
    } else if (op == 0x9c) { /* DW_OP_call_frame_cfa */
      if (!have) { out->kind = ELF_LOC_CFA; have = 1; }
    } else {
      return; /* composite/unknown expression: keep what was decoded */
    }
  }
}

static int loclist_first(const unsigned char *loc, size_t size, uint64_t off,
                         const unsigned char **expr, uint16_t *len) {
  while (loc && off + 16 <= size) {
    uint64_t begin = rd64(loc + off), end = rd64(loc + off + 8);
    off += 16;
    if (!begin && !end) return 0;
    if (begin == UINT64_MAX) continue; /* explicit base address selection */
    if (off + 2 > size) return 0;
    uint16_t n = rd16(loc + off);
    off += 2;
    if (n > size - off) return 0;
    *expr = loc + off;
    *len = n;
    return 1;
  }
  return 0;
}

static size_t name_hash(const char *s) {
  size_t h = (size_t)14695981039346656037u;
  for (const unsigned char *p = (const unsigned char *)s; p && *p; ++p) {
    h ^= (size_t)*p;
    h *= (size_t)1099511628211u;
  }
  return h;
}

/* Name index over db->funcs: attach_locals resolves one function per variable
 * DIE, the REPL resolves one per command, and a linear strcmp over every
 * symbol is quadratic on large images. Built once per ElfDbg. */
static int build_function_index(ElfDbg *db) {
  size_t cap = 64;
  while (cap < (db->nfuncs + 1) * 2) cap *= 2;
  size_t *tab = calloc(cap, sizeof *tab);
  if (!tab) return 0;
  for (size_t i = 0; i < db->nfuncs; ++i) {
    size_t pos = name_hash(db->funcs[i].name) & (cap - 1);
    while (tab[pos]) pos = (pos + 1) & (cap - 1);
    tab[pos] = i + 1;
  }
  db->func_name_index = tab;
  db->func_name_cap = cap;
  return 1;
}

static const ElfDbgFunction *function_named_at(const ElfDbg *db, const char *name,
                                                const uint64_t *addr) {
  if (!db || !name || !*name) return NULL;
  if (!db->func_name_index || !db->func_name_cap) return NULL;
  size_t cap = db->func_name_cap;
  size_t pos = name_hash(name) & (cap - 1);
  for (size_t probe = 0; probe < cap; ++probe) {
    size_t slot = db->func_name_index[(pos + probe) & (cap - 1)];
    if (!slot) return NULL;
    const ElfDbgFunction *fn = &db->funcs[slot - 1];
    if ((!addr || fn->addr == *addr) && !strcmp(fn->name, name)) return fn;
  }
  return NULL;
}

/* Find the DWARF5 .debug_loclists expression covering pc.  Handles the
 * standard DW_LLE encodings; startx forms resolve through .debug_addr. */
static int loclists_expr_at(const ElfDbg *db, uint64_t off, uint64_t size,
                            uint64_t addr_base,
                            uint64_t base_addr, uint64_t pc, const uint8_t **expr,
                            uint16_t *len) {
  const unsigned char *sec = db->loclists;
  if (size > db->loclists_sz) return 0;
  const uint8_t *default_expr = NULL;
  uint16_t default_len = 0;
  uint64_t base = base_addr;
  while (sec && off < size) {
    uint8_t kind = sec[off++];
    const unsigned char *q = sec + off, *end = sec + size;
    uint64_t x = 0, y = 0, begin = 0, stop = 0;
    int have_range = 0;
    switch (kind) {
    case 0x00: /* end_of_list */
      *expr = default_expr; *len = default_len;
      return default_expr != NULL;
    case 0x01: /* base_addressx */
      if (!read_uleb(q, end, &q, &x)) return 0;
      if (!debug_addr_at(db, addr_base, x, &base)) return 0;
      off = (size_t)(q - sec);
      break;
    case 0x02: /* startx_endx */
      if (!read_uleb(q, end, &q, &x) || !read_uleb(q, end, &q, &y)) return 0;
      if (!debug_addr_at(db, addr_base, x, &begin) ||
          !debug_addr_at(db, addr_base, y, &stop)) return 0;
      off = (size_t)(q - sec);
      have_range = 1;
      break;
    case 0x03: /* startx_length */
      if (!read_uleb(q, end, &q, &x) || !read_uleb(q, end, &q, &y)) return 0;
      if (!debug_addr_at(db, addr_base, x, &begin) || y > UINT64_MAX - begin) return 0;
      stop = begin + y;
      off = (size_t)(q - sec);
      have_range = 1;
      break;
    case 0x04: /* offset_pair */
      if (!read_uleb(q, end, &q, &x) || !read_uleb(q, end, &q, &y)) return 0;
      if (x > UINT64_MAX - base || y > UINT64_MAX - base) return 0;
      begin = base + x; stop = base + y;
      off = (size_t)(q - sec);
      have_range = 1;
      break;
    case 0x05: { /* default_location */
      uint64_t n = 0;
      if (!read_uleb(q, end, &q, &n) || n > (uint64_t)(end - q) || n > UINT16_MAX) return 0;
      default_expr = q; default_len = (uint16_t)n;
      off = (size_t)(q - sec) + n;
      break;
    }
    case 0x06: /* base_address */
      if (size - off < 8) return 0;
      base = rd64(sec + off); off += 8;
      break;
    case 0x07: /* start_end */
      if (size - off < 16) return 0;
      begin = rd64(sec + off); stop = rd64(sec + off + 8); off += 16;
      have_range = 1;
      break;
    case 0x08: /* start_length */
      if (size - off < 8) return 0;
      begin = rd64(q); q += 8;
      if (!read_uleb(q, end, &q, &y) || y > UINT64_MAX - begin) return 0;
      stop = begin + y;
      off = (size_t)(q - sec);
      have_range = 1;
      break;
    default:
      return 0;
    }
    if (have_range) {
      uint64_t n = 0;
      q = sec + off;
      if (!read_uleb(q, end, &q, &n) || n > (uint64_t)(end - q) || n > UINT16_MAX) return 0;
      off = (size_t)(q - sec);
      if (pc >= begin && pc < stop) { *expr = q; *len = (uint16_t)n; return 1; }
      off += (size_t)n;
    }
  }
  return 0;
}

static void attach_locals(ElfDbg *db, const Dies *dies,
                          const unsigned char *loc, size_t loc_size) {
  TypeMemo *memo = calloc(dies->n ? dies->n : 1, sizeof *memo);
  TypeArena arena = {0};
  if (!memo) return;
  for (size_t i = 0; i < dies->n; ++i) {
    const Die *d = &dies->v[i];
    if (d->tag != DW_TAG_variable && d->tag != DW_TAG_formal_parameter) continue;
    size_t owner = d->parent;
    while (owner != UINT64_MAX && dies->v[owner].tag != DW_TAG_subprogram)
      owner = dies->v[owner].parent;
    if (owner == UINT64_MAX) continue;
    const Die *sp = &dies->v[owner];
    ElfDbgFunction *fn = (ElfDbgFunction *)function_named_at(
        db, sp->linkage_name ? sp->linkage_name : sp->name,
        sp->has_low_pc ? &sp->low_pc : NULL);
    if (!fn) continue;
    if (fn->frame_base.kind == ELF_LOC_NONE && sp->has_frame_base_expr)
      location_expression(sp->frame_base_expr, sp->frame_base_len, &fn->frame_base);
    const Die *decl = decl_die(dies, d, 0);
    if (!decl || !decl->name || !*decl->name) continue;
    int duplicate = 0;
    for (size_t j = 0; j < fn->nlocals; ++j)
      if (!strcmp(fn->locals[j].name, decl->name)) { duplicate = 1; break; }
    if (duplicate) continue;
    AirReflectType type = {.kind = AIR_REFLECT_INTEGER, .align = 1};
    if (decl->type_target)
      (void)resolve_type_at(dies, memo, &arena, decl->type_target, 0, &type);
    const Die *type_die = decl->type_target ? die_at(dies, decl->type_target) : NULL;
    const unsigned stars = pointer_stars(dies, type_die, 0);
    const uint64_t elements = total_elements(dies, type_die, 0);
    if (!elements || stars > 255) continue;
    int reg = -1;
    int64_t frame = 0;
    ElfDbgLocalLoc loc_desc = {0};
    const Die *placed = (d->has_location_expr || d->has_location_listx ||
                         d->has_location_list) ? d : decl;
    const Die *cu = &dies->v[placed->cu_root];
    if (placed->has_location_expr) {
      location_expression(placed->location_expr, placed->location_len, &loc_desc);
    } else if (placed->addr_size == 8 && placed->has_location_listx) {
      /* DWARF32 lists: offsets are relative to the owning CU's table base. */
      uint64_t base = cu->cu_loclists_base;
      if (db->loclists && base >= 12 && base <= db->loclists_sz) {
        const unsigned char *head = db->loclists + base - 12;
        uint64_t end = base - 8 + rd32(head);
        uint64_t count = rd32(head + 8);
        if (rd32(head) != UINT32_MAX && end >= base && end <= db->loclists_sz &&
            rd16(head + 4) == 5 && head[6] == 8 && head[7] == 0 &&
            count <= (end - base) / 4 && placed->location_listx < count) {
          uint64_t off = rd32(db->loclists + base + placed->location_listx * 4);
          if (off >= count * 4 && off < end - base) {
            loc_desc.kind = ELF_LOC_LOCLIST;
            loc_desc.list_offset = base + off;
            loc_desc.list_end = end;
          }
        }
      }
    } else if (placed->has_location_list) {
      if (placed->location_v5) {
        if (placed->addr_size == 8 && placed->location_list < db->loclists_sz) {
          loc_desc.kind = ELF_LOC_LOCLIST;
          loc_desc.list_offset = placed->location_list;
          loc_desc.list_end = db->loclists_sz;
        }
      } else {
        const unsigned char *expr = NULL;
        uint16_t len = 0;
        if (loclist_first(loc, loc_size, placed->location_list, &expr, &len))
          location_expression(expr, len, &loc_desc);
      }
    }
    if (loc_desc.kind == ELF_LOC_LOCLIST) {
      loc_desc.addr_base = cu->cu_addr_base;
      loc_desc.base_addr = cu->cu_low_pc;
    }
    loc_desc.size = type.size;
    loc_desc.is_signed = type.storage == AIR_STORAGE_SIGNED_INTEGER;
    if (loc_desc.kind == ELF_LOC_REGISTER) reg = loc_desc.reg;
    else if (loc_desc.kind == ELF_LOC_BREG && loc_desc.reg == 6) frame = loc_desc.offset; /* rbp */
    else if (loc_desc.kind == ELF_LOC_FBREG) frame = loc_desc.offset;
    else if (loc_desc.kind == ELF_LOC_CFA) frame = 8; /* legacy CFA+8 convention */
    AirReflectDecl rd = {
      .name = decl->name,
      .type_name = type_name(dies, type_die, 0),
      .kind = d->tag == DW_TAG_formal_parameter ? AIR_DECL_PARAMETER : AIR_DECL_OBJECT,
      .type = type,
      .pointer_stars = stars,
      .total_elements = elements,
    };
    if (reg >= 0) { rd.location = AIR_LOCATION_REGISTER; rd.location_value = reg; }
    else if (frame) {
      if (frame < INT32_MIN || frame > INT32_MAX) continue;
      rd.location = AIR_LOCATION_FRAME;
      rd.location_value = (int32_t)frame;
    }
    AirReflectDebugLocal local;
    if (!air_reflect_debug_local(&rd, &local)) continue;
    AirReflectDebugLocal *grown =
        realloc(fn->locals, (fn->nlocals + 1) * sizeof *grown);
    if (!grown) break;
    fn->locals = grown;
    ElfDbgLocalLoc *grown_loc =
        realloc(fn->local_locs, (fn->nlocals + 1) * sizeof *grown_loc);
    if (!grown_loc) break;
    fn->local_locs = grown_loc;
    fn->locals[fn->nlocals] = local;
    fn->local_locs[fn->nlocals] = loc_desc;
    ++fn->nlocals;
  }
  free(memo);
  type_arena_release(&arena);
}

static void parse_debug_info(ElfDbg *db, const unsigned char *info, size_t info_size,
                             const unsigned char *abbrev, size_t abbrev_size,
                             const unsigned char *str, size_t str_size,
                             const unsigned char *line_str, size_t line_str_size,
                             const unsigned char *loc, size_t loc_size,
                             const unsigned char *str_offsets, size_t str_offsets_size,
                             const unsigned char *addr, size_t addr_size) {
  if (!info || !abbrev) return;
  Dies dies = {0};
  DwarfStrings strings = {str, str_size, line_str, line_str_size,
                          str_offsets, str_offsets_size, addr, addr_size, 0, 0, 0, 0};
  if (collect_dies(&dies, info, info_size, abbrev, abbrev_size, &strings)) {
    if (build_child_index(&dies))
      attach_locals(db, &dies, loc, loc_size);
  }
  free_child_index(&dies);
  free(dies.v);
}

static int cmp_func_addr(const void *a, const void *b) {
  const ElfDbgFunction *x = a, *y = b;
  if (x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
  return strcmp(x->name, y->name);
}
/* (addr,name) is a total order unless two entries are identical. */
static inline int elf_func_less(ElfDbgFunction a, ElfDbgFunction b) {
  if (a.addr != b.addr) return a.addr < b.addr;
  return strcmp(a.name, b.name) < 0;
}
AIR_DEFINE_SORT(elf_func_sort, ElfDbgFunction, elf_func_less)

/* Stable LSD radix sort of line rows: address ascending, and at equal
 * addresses end_seq markers before real rows (so a new sequence starting at
 * the previous sequence's end address stays visible). Five passes (one bit
 * for end_seq, four 16-bit address digits) avoid the merge-sort memcpy churn
 * that dominated a large image's decode. */
static void sort_rows(LineRow *rows, size_t n) {
  if (n < 2) return;
  LineRow *tmp = malloc(n * sizeof *tmp);
  uint32_t *count = malloc(65536u * sizeof *count);
  if (!tmp || !count) { free(tmp); free(count); return; } /* rows stay in file order */
  LineRow *src = rows, *dst = tmp;
  for (unsigned pass = 0; pass < 5; ++pass) {
    unsigned digits = pass ? 65536u : 2u;
    memset(count, 0, digits * sizeof *count);
    if (pass == 0) {
      for (size_t i = 0; i < n; ++i) ++count[src[i].end_seq ? 0u : 1u];
    } else {
      unsigned shift = (pass - 1) * 16u;
      for (size_t i = 0; i < n; ++i) ++count[(uint32_t)(src[i].addr >> shift) & 0xffffu];
    }
    uint32_t sum = 0;
    for (unsigned d = 0; d < digits; ++d) {
      uint32_t c = count[d];
      count[d] = sum;
      sum += c;
    }
    if (pass == 0) {
      for (size_t i = 0; i < n; ++i) dst[count[src[i].end_seq ? 0u : 1u]++] = src[i];
    } else {
      unsigned shift = (pass - 1) * 16u;
      for (size_t i = 0; i < n; ++i)
        dst[count[(uint32_t)(src[i].addr >> shift) & 0xffffu]++] = src[i];
    }
    LineRow *swap = src; src = dst; dst = swap;
  }
  if (src != rows) memcpy(rows, src, n * sizeof *rows);
  free(tmp);
  free(count);
}

static int source_matches(const char *candidate, const char *wanted) {
  if (!wanted || !*wanted) return 1;
  if (!candidate || !*candidate) return 0;
  if (!strcmp(candidate, wanted)) return 1;
  /* Also accept matching basename when DWARF recorded a relative path and the
   * caller passed a canonical path (or vice versa). */
  const char *cb = strrchr(candidate, '/');
  const char *wb = strrchr(wanted, '/');
  cb = cb ? cb + 1 : candidate;
  wb = wb ? wb + 1 : wanted;
  return !strcmp(cb, wb);
}

ElfDbg *elf_dbg_open(const char *path, const char **why) {
  *why = "cannot open ELF executable";
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
  long fsz = ftell(f);
  if (fsz < 64 || fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    *why = "file is too small to be an ELF64 image";
    return NULL;
  }
  ElfDbg *db = calloc(1, sizeof *db);
  if (!db) { fclose(f); *why = "out of memory"; return NULL; }
  db->len = (size_t)fsz;
  db->buf = malloc(db->len);
  if (!db->buf || fread(db->buf, 1, db->len, f) != db->len) {
    fclose(f);
    elf_dbg_close(db);
    *why = "cannot read ELF executable";
    return NULL;
  }
  fclose(f);

  const unsigned char *b = db->buf;
  if (b[0] != 0x7f || b[1] != 'E' || b[2] != 'L' || b[3] != 'F' ||
      b[4] != ELF_CLASS64 || b[5] != ELF_DATA2LSB) {
    elf_dbg_close(db);
    *why = "not a little-endian ELF64 image";
    return NULL;
  }
  db->elf_type = rd16(b + 16);
  uint64_t phoff = rd64(b + 32), shoff = rd64(b + 40);
  uint16_t phentsize = rd16(b + 54), phnum = rd16(b + 56);
  uint16_t shentsize = rd16(b + 58), shnum = rd16(b + 60), shstrndx = rd16(b + 62);

  /* Record PT_PHDR virtual address so live PIE runs can compute load bias from AT_PHDR. */
  if (phoff && phentsize >= 56 && phoff <= db->len &&
      (uint64_t)phnum <= (db->len - phoff) / phentsize) {
    for (uint16_t i = 0; i < phnum; ++i) {
      const unsigned char *ph = b + phoff + (size_t)i * phentsize;
      if (rd32(ph) == ELF_PT_PHDR) {
        db->phdr_vaddr = rd64(ph + 16);
        break;
      }
    }
  }

  if (!shoff || shentsize < 64 || !shnum || shstrndx >= shnum ||
      shoff > db->len || (uint64_t)shnum > (db->len - shoff) / shentsize) {
    elf_dbg_close(db);
    *why = "ELF image has no valid section table";
    return NULL;
  }
  const unsigned char *shstr_hdr = b + shoff + (size_t)shstrndx * shentsize;
  uint64_t shstr_off = rd64(shstr_hdr + 24), shstr_sz = rd64(shstr_hdr + 32);
  if (shstr_off > db->len || shstr_sz > db->len - shstr_off) {
    elf_dbg_close(db);
    *why = "invalid ELF section name table";
    return NULL;
  }
  const char *shstr = (const char *)(b + shstr_off);

  const unsigned char *symtab = NULL, *strtab = NULL;
  size_t symtab_sz = 0, sym_entsize = 24, strtab_sz = 0;
  const unsigned char *dline = NULL, *dline_str = NULL, *dstr = NULL;
  const unsigned char *dinfo = NULL, *dabbrev = NULL, *dloc = NULL;
  const unsigned char *dstr_offsets = NULL, *daddr = NULL, *dloclists = NULL;
  size_t dline_sz = 0, dline_str_sz = 0, dstr_sz = 0;
  size_t dinfo_sz = 0, dabbrev_sz = 0, dloc_sz = 0;
  size_t dstr_offsets_sz = 0, daddr_sz = 0, dloclists_sz = 0;
#if defined(AIR_ENABLE_REFLECTION)
  const unsigned char *areflect = NULL;
  size_t areflect_sz = 0;
#endif

  for (uint16_t i = 0; i < shnum; ++i) {
    const unsigned char *sh = b + shoff + (size_t)i * shentsize;
    uint32_t name_off = rd32(sh);
    uint32_t type = rd32(sh + 4);
    uint64_t sh_flags = rd64(sh + 8);
    uint64_t off = rd64(sh + 24), sz = rd64(sh + 32);
    uint32_t link = rd32(sh + 40);
    uint64_t entsize = rd64(sh + 56);
    /* Names are consumed with strcmp/strncmp: require a terminator inside
       the string table, not merely an in-range start offset. */
    if (name_off >= shstr_sz ||
        !memchr(shstr + name_off, 0, shstr_sz - name_off)) continue;
    const char *sname = shstr + name_off;
    if (off > db->len || sz > db->len - off) continue;

    const unsigned char *data = b + off;
    size_t dsize = (size_t)sz;
    char zdebug_name[64];
    const char *logical = sname;
    int compressed = (sh_flags & ELF_SHF_COMPRESSED) != 0;
    if (!strncmp(sname, ".zdebug_", 8)) {
      /* Legacy GNU name: map ".zdebug_x" onto ".debug_x" after decompressing. */
      int n = snprintf(zdebug_name, sizeof zdebug_name, ".debug_%s", sname + 8);
      if (n > 0 && (size_t)n < sizeof zdebug_name) {
        logical = zdebug_name;
        compressed = 1;
      }
    }
    if (compressed && sz &&
        !decompress_section(db, data, dsize, sname, &data, &dsize))
      continue;

    if (type == ELF_SHT_SYMTAB && entsize >= 24 && link < shnum) {
      const unsigned char *lsh = b + shoff + (size_t)link * shentsize;
      uint64_t loff = rd64(lsh + 24), lsz = rd64(lsh + 32);
      if (rd32(lsh + 4) == ELF_SHT_STRTAB && loff <= db->len && lsz <= db->len - loff) {
        symtab = data; symtab_sz = dsize; sym_entsize = (size_t)entsize;
        strtab = b + loff; strtab_sz = (size_t)lsz;
      }
    } else if (!strcmp(logical, ".debug_line")) {
      dline = data; dline_sz = dsize;
    } else if (!strcmp(logical, ".debug_line_str")) {
      dline_str = data; dline_str_sz = dsize;
    } else if (!strcmp(logical, ".debug_str")) {
      dstr = data; dstr_sz = dsize;
    } else if (!strcmp(logical, ".debug_info")) {
      dinfo = data; dinfo_sz = dsize;
    } else if (!strcmp(logical, ".debug_abbrev")) {
      dabbrev = data; dabbrev_sz = dsize;
    } else if (!strcmp(logical, ".debug_loc")) {
      dloc = data; dloc_sz = dsize;
    } else if (!strcmp(logical, ".debug_str_offsets")) {
      dstr_offsets = data; dstr_offsets_sz = dsize;
    } else if (!strcmp(logical, ".debug_addr")) {
      daddr = data; daddr_sz = dsize;
    } else if (!strcmp(logical, ".debug_loclists")) {
      dloclists = data; dloclists_sz = dsize;
#if defined(AIR_ENABLE_REFLECTION)
    } else if (!strcmp(logical, AIR_REFLECT_SECTION_NAME)) {
      areflect = data; areflect_sz = dsize;
#endif
    } else if (!strcmp(logical, ".eh_frame")) {
      db->eh_frame = data;
      db->eh_frame_sz = dsize;
      db->eh_frame_addr = rd64(sh + 16);
    }
  }

  if (!symtab || !dline) {
    /* elf_dbg_close frees db: keep the compression diagnostic before closing. */
    int compressed_unsupported = db->compressed_unsupported;
    elf_dbg_close(db);
    switch (compressed_unsupported) {
    case 1: *why = "compressed ELF debug sections (SHF_COMPRESSED/.zdebug) need zlib support in airdb"; break;
    case 2: *why = "ELF debug sections use zstd compression, which airdb does not support"; break;
    case 3: *why = "ELF debug sections use an unsupported compression type"; break;
    default: *why = "ELF image has no DWARF line table or symbol table (stripped or built without -g)"; break;
    }
    return NULL;
  }

  if (!parse_debug_line(db, dline, dline_sz, dline_str, dline_str_sz, dstr, dstr_sz)) {
    elf_dbg_close(db);
    *why = "cannot decode DWARF .debug_line section";
    return NULL;
  }
  sort_rows(db->rows, db->nrows);

  size_t nsyms = symtab_sz / sym_entsize;
  for (size_t i = 0; i < nsyms; ++i) {
    const unsigned char *sym = symtab + i * sym_entsize;
    uint32_t st_name = rd32(sym);
    uint8_t st_info = sym[4];
    uint16_t st_shndx = rd16(sym + 6);
    uint64_t st_value = rd64(sym + 8);
    uint64_t st_size = rd64(sym + 16);
    if ((st_info & 0xfu) != ELF_STT_FUNC || !st_shndx || !st_size) continue;
    /* In a relocatable object st_value is an offset inside its section, so 0
       is a valid function address and the section's sh_addr must be added. */
    if (db->elf_type == ELF_ET_REL && st_shndx < shnum)
      st_value += rd64(b + shoff + (size_t)st_shndx * shentsize + 16);
    else if (!st_value)
      continue;
    if (st_name >= strtab_sz ||
        !memchr(strtab + st_name, 0, strtab_sz - st_name)) continue;
    if (!grow_buf((void **)&db->funcs, &db->cfuncs, db->nfuncs + 1, sizeof *db->funcs)) {
      elf_dbg_close(db);
      *why = "out of memory";
      return NULL;
    }
    db->funcs[db->nfuncs++] = (ElfDbgFunction){
      .name = (const char *)(strtab + st_name),
      .addr = st_value,
      .size = st_size,
      .source = "",
    };
  }
  if (db->nfuncs > 1) elf_func_sort(db->funcs, db->nfuncs);
  if (db->nfuncs) {
    db->func_addrs = malloc(db->nfuncs * sizeof *db->func_addrs);
    if (!db->func_addrs) {
      elf_dbg_close(db);
      *why = "out of memory";
      return NULL;
    }
    for (size_t i = 0; i < db->nfuncs; ++i) db->func_addrs[i] = db->funcs[i].addr;
  }
  if (!build_function_index(db)) {
    elf_dbg_close(db);
    *why = "out of memory";
    return NULL;
  }

  /* Populate each function's mapped source range from the sorted line rows. */
  for (size_t i = 0; i < db->nfuncs; ++i) {
    ElfDbgFunction *fn = &db->funcs[i];
    uint64_t fn_end = fn->addr + fn->size;
    /* Binary search for the first row >= fn->addr. */
    size_t lo = 0, hi = db->nrows;
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (db->rows[mid].addr < fn->addr) lo = mid + 1;
      else hi = mid;
    }
    for (size_t r = lo; r < db->nrows && db->rows[r].addr < fn_end; ++r) {
      if (db->rows[r].end_seq || !db->rows[r].line) continue;
      if (!fn->mapped_lines) {
        fn->first_line = fn->last_line = db->rows[r].line;
        if (db->rows[r].file_idx < db->nfiles) fn->source = db->files[db->rows[r].file_idx];
      } else {
        if (db->rows[r].line < fn->first_line) fn->first_line = db->rows[r].line;
        if (db->rows[r].line > fn->last_line) fn->last_line = db->rows[r].line;
      }
      fn->mapped_lines++;
    }
  }

  /* .debug_info is optional: C23 line-only objects and older toolchains
   * simply have no declarations. A malformed info section never discards
   * the already decoded line table. */
  db->loclists = dloclists;
  db->loclists_sz = dloclists_sz;
  db->debug_addr = daddr;
  db->debug_addr_sz = daddr_sz;
  parse_debug_info(db, dinfo, dinfo_sz, dabbrev, dabbrev_sz,
                   dstr, dstr_sz, dline_str, dline_str_sz, dloc, dloc_sz,
                   dstr_offsets, dstr_offsets_sz, daddr, daddr_sz);
#if defined(AIR_ENABLE_REFLECTION)
  /* .air.reflect is optional: if present and valid, decode it into the owned
   * registry so the interactive REPL and print command can format typed locals
   * and structs even when DWARF omits detailed layout facts. */
  if (areflect && areflect_sz) {
    if (air_reflect_decode_section(&db->reflect, areflect, areflect_sz))
      db->has_reflect = 1;
  }
#endif
  *why = NULL;
  return db;
}

void elf_dbg_close(ElfDbg *db) {
  if (!db) return;
  for (size_t i = 0; i < db->nfiles; ++i) free(db->files[i]);
  for (size_t i = 0; i < db->nfuncs; ++i) {
    free(db->funcs[i].locals);
    free(db->funcs[i].local_locs);
  }
  for (size_t i = 0; i < db->ndecomp; ++i) free(db->decomp[i]);
  free(db->decomp);
#if defined(AIR_ENABLE_REFLECTION)
  if (db->has_reflect) air_reflect_free(&db->reflect);
#endif
  free(db->files);
  free(db->rows);
  free(db->funcs);
  free(db->func_addrs);
  free(db->func_name_index);
  free(db->buf);
  free(db);
}

ElfDbgStats elf_dbg_stats(const ElfDbg *db) {
  ElfDbgStats s = {
    .functions = db->nfuncs,
    .line_rows = db->nrows,
    .files = db->nfiles,
#if defined(AIR_ENABLE_REFLECTION)
    .reflect_types = db->has_reflect ? db->reflect.type_count : 0,
    .reflect_funcs = db->has_reflect ? db->reflect.func_count : 0,
#endif
    .elf_type = db->elf_type,
    .phdr_vaddr = db->phdr_vaddr,
  };
  for (size_t i = 0; i < db->nfuncs; ++i)
    if (db->funcs[i].mapped_lines) s.functions_with_lines++;
  return s;
}

#if defined(AIR_ENABLE_REFLECTION)
const AirReflectRegistry *elf_dbg_reflect(const ElfDbg *db) {
  return (db && db->has_reflect) ? &db->reflect : NULL;
}
#endif

const ElfDbgFunction *elf_dbg_function(const ElfDbg *db, const char *name) {
  return function_named_at(db, name, NULL);
}

int elf_dbg_exact_line(const ElfDbg *db, const char *source_opt,
                       const char *function, uint32_t line,
                       uint64_t *out_addr, uint32_t *out_fn_offset,
                       const char **out_source) {
  const ElfDbgFunction *fn = elf_dbg_function(db, function);
  if (!fn || !line) return 0;
  uint64_t fn_end = fn->addr + fn->size;
  size_t lo = 0, hi = db->nrows;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (db->rows[mid].addr < fn->addr) lo = mid + 1;
    else hi = mid;
  }
  for (size_t r = lo; r < db->nrows && db->rows[r].addr < fn_end; ++r) {
    if (db->rows[r].end_seq || db->rows[r].line != line) continue;
    const char *src = db->rows[r].file_idx < db->nfiles ? db->files[db->rows[r].file_idx] : "";
    if (!source_matches(src, source_opt)) continue;
    *out_addr = db->rows[r].addr;
    if (out_fn_offset) *out_fn_offset = (uint32_t)(db->rows[r].addr - fn->addr);
    if (out_source) *out_source = src;
    return 1;
  }
  return 0;
}

int elf_dbg_pc(const ElfDbg *db, uint64_t addr,
               const char **out_function, const char **out_source,
               uint32_t *out_line, uint32_t *out_fn_offset) {
  /* Find the enclosing STT_FUNC symbol via binary search on start address.
   * Search the compact address array, then index funcs[] once. */
  const ElfDbgFunction *fn = NULL;
  size_t lo = 0, hi = db->nfuncs;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (db->func_addrs[mid] <= addr) lo = mid + 1;
    else hi = mid;
  }
  if (lo > 0) {
    const ElfDbgFunction *cand = &db->funcs[lo - 1];
    if (addr >= cand->addr && addr - cand->addr < cand->size) fn = cand;
  }

  /* Find the most recent non-end_seq line row at or before addr. */
  const char *src = "";
  uint32_t line = 0;
  size_t rlo = 0, rhi = db->nrows;
  while (rlo < rhi) {
    size_t mid = rlo + (rhi - rlo) / 2;
    if (db->rows[mid].addr <= addr) rlo = mid + 1;
    else rhi = mid;
  }
  if (rlo > 0 && !db->rows[rlo - 1].end_seq) {
    const LineRow *row = &db->rows[rlo - 1];
    /* Do not bleed a line row from a different function into an unmapped prologue. */
    if (!fn || row->addr >= fn->addr) {
      line = row->line;
      if (row->file_idx < db->nfiles) src = db->files[row->file_idx];
    }
  }
  if (!fn && !line) return 0;
  if (out_function) *out_function = fn ? fn->name : "";
  if (out_source) *out_source = src;
  if (out_line) *out_line = line;
  if (out_fn_offset) *out_fn_offset = fn ? (uint32_t)(addr - fn->addr) : 0;
  return 1;
}

int elf_dbg_eh_frame(const ElfDbg *db, const uint8_t **data, size_t *size,
                     uint64_t *addr) {
  if (!db || !db->eh_frame || !db->eh_frame_sz) return 0;
  if (data) *data = db->eh_frame;
  if (size) *size = db->eh_frame_sz;
  if (addr) *addr = db->eh_frame_addr;
  return 1;
}

int elf_dbg_local_at(const ElfDbg *db, const ElfDbgLocalLoc *base, uint64_t pc,
                     ElfDbgLocalLoc *out) {
  if (!db || !base || !out) return 0;
  *out = *base;
  if (base->kind != ELF_LOC_LOCLIST) return 1;
  const uint8_t *expr = NULL;
  uint16_t len = 0;
  if (!loclists_expr_at(db, base->list_offset, base->list_end,
                        base->addr_base, base->base_addr,
                        pc, &expr, &len))
    return 0;
  location_expression(expr, len, out);
  out->size = base->size;
  out->is_signed = base->is_signed;
  return out->kind != ELF_LOC_NONE;
}
