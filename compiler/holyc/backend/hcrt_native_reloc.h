#ifndef AIWN_HCRT_NATIVE_RELOC_H
#define AIWN_HCRT_NATIVE_RELOC_H

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/hcrt_lto.h"

/* In-memory x64 HCRT emission plan, not an object file or a loader. The
 * caller owns the semantic proof that named data are ordinary imports or
 * finalized local symbols (no heap globals, TLS, or raw asm fixups). */
enum {
  HCRT_NATIVE_MAX_DATA = 24, HCRT_NATIVE_MAX_FIXUPS = 48,
  HCRT_NATIVE_MAX_IMAGE = 8192, HCRT_NATIVE_NAME_MAX = 96
};

typedef enum {
  HCRT_NATIVE_BYTES, HCRT_NATIVE_ABS64, HCRT_NATIVE_SHORT
} HcrtNativeDataKind;

typedef struct {
  HcrtNativeDataKind kind;
  size_t align, size;
  const uint8_t *bytes; /* Borrowed literal, only for BYTES. */
  char name[HCRT_NATIVE_NAME_MAX]; /* Named kinds only; copied by value. */
  int64_t addend; /* HolyC misc->offset, not the AIR intra-blob offset. */
} HcrtNativeData;

typedef enum {
  HCRT_NATIVE_FIXUP_ABS64, HCRT_NATIVE_FIXUP_CALL32, HCRT_NATIVE_FIXUP_ADDR32
} HcrtNativeFixupKind;

typedef struct {
  HcrtNativeFixupKind kind;
  unsigned site;
  char name[HCRT_NATIVE_NAME_MAX];
  int64_t addend;
} HcrtNativeFixup;

typedef struct {
  uint8_t *bytes;
  size_t size, text_size;
  unsigned nfixups;
  HcrtNativeFixup fixup[HCRT_NATIVE_MAX_FIXUPS];
} HcrtNativeImage;

static inline void hcrt_native_image_dispose(HcrtNativeImage *image) {
  if (image) { free(image->bytes); *image=(HcrtNativeImage){0}; }
}

static inline int hcrt_native_name(const char name[HCRT_NATIVE_NAME_MAX]) {
  if (!name[0]) return 0;
  for (unsigned i=0; i<HCRT_NATIVE_NAME_MAX; ++i) {
    unsigned c=(unsigned char)name[i];
    if (!c) return strcmp(name,"__Fs") && strcmp(name,"__Gs");
    if (!((c>='a'&&c<='z') || (c>='A'&&c<='Z') || c=='_' ||
          (i && c>='0'&&c<='9'))) return 0;
  }
  return 0;
}

static inline int hcrt_native_data_supported(const HcrtNativeData *d) {
  if (!d || !d->align || d->align>16 || (d->align&(d->align-1)) ||
      !d->size || d->size>HCRT_NATIVE_MAX_IMAGE) return 0;
  switch (d->kind) {
  case HCRT_NATIVE_BYTES:
    return d->bytes && !d->name[0] && !d->addend;
  case HCRT_NATIVE_ABS64:
  case HCRT_NATIVE_SHORT:
    return !d->bytes && d->size==8 && d->align==8 &&
           d->addend>=INT32_MIN && d->addend<=INT32_MAX && hcrt_native_name(d->name);
  default:
    return 0;
  }
}

/* x64's encoded displacement is relative to the byte after the field. This
 * checks range before the existing CAOT writer commits a late fixup. */
static inline int hcrt_native_x64_disp32(uint64_t target, uint64_t site,
                                         int64_t addend, int32_t *out) {
  int64_t bound, disp;
  if (!out || target>INT64_MAX || site>INT64_MAX-4 ||
      __builtin_add_overflow((int64_t)target,addend,&bound) ||
      __builtin_sub_overflow(bound,(int64_t)site+4,&disp) ||
      disp<INT32_MIN || disp>INT32_MAX) return 0;
  *out=(int32_t)disp;
  return 1;
}

static inline int hcrt_native_zero_rel32(const uint8_t *text, size_t size, size_t site) {
  return text && site<=size && size-site>=4 &&
         !text[site] && !text[site+1] && !text[site+2] && !text[site+3];
}

static inline int hcrt_native_x64_call_site(const uint8_t *text, size_t size, size_t site) {
  return site>=1 && hcrt_native_zero_rel32(text,size,site) &&
         (text[site-1]==0xe8 || text[site-1]==0xe9);
}

static inline int hcrt_native_x64_address_site(const uint8_t *text, size_t size, size_t site) {
  /* AIR x64_lea_rip: REX.W [R], 8D, mod=00/rm=101, disp32. */
  return site>=3 && hcrt_native_zero_rel32(text,size,site) &&
         (text[site-3]&~4u)==0x48 && text[site-2]==0x8d && (text[site-1]&0xc7u)==0x05;
}

static inline size_t hcrt_native_align(size_t x, size_t align) {
  return (x+align-1)&~(align-1);
}

static inline int hcrt_native_note(HcrtNativeImage *image, HcrtNativeFixupKind kind,
                                   size_t site, const HcrtNativeData *d) {
  if (image->nfixups==HCRT_NATIVE_MAX_FIXUPS) return 0;
  HcrtNativeFixup *f=&image->fixup[image->nfixups++];
  *f=(HcrtNativeFixup){.kind=kind,.site=(unsigned)site,.addend=d->addend};
  /* All name bytes written past the terminator stay zero. */
  strcpy(f->name,d->name);
  return 1;
}

/* Transcribe emitter-owned unresolved x64 fields into an ordinary native
 * HCRT body. Only intra-body RIP references are resolved here. Symbolic
 * fixups remain named with the original addend; the CAOT owner must validate
 * their final binding and map them to IET_IMM_I64/IET_REL_I32. Preserve the
 * streaming layout (including zero DK_SHORT slots) for exact fallback.
 * On failure never change inputs, the output or any destination image. */
static inline int hcrt_native_pack_x64(const AirMachineCode *code, const AirRelocs *relocs,
                                      const HcrtNativeData *data, unsigned ndata,
                                      HcrtNativeImage *out) {
  if (!out || out->bytes || out->size || out->text_size || out->nfixups ||
      !code || !code->bytes || !code->size || code->size>HCRT_NATIVE_MAX_IMAGE ||
      !relocs || (relocs->count && !relocs->items) || relocs->count>HCRT_NATIVE_MAX_FIXUPS ||
      ndata>HCRT_NATIVE_MAX_DATA || (ndata && !data)) return 0;
  size_t offset[HCRT_NATIVE_MAX_DATA];
  unsigned begin[HCRT_NATIVE_MAX_FIXUPS];
  int32_t disp[HCRT_NATIVE_MAX_FIXUPS];
  HcrtNativeImage img={.text_size=code->size};
  size_t start=hcrt_native_align(code->size,16), end=start;
  for (unsigned i=0; i<ndata; ++i) {
    const HcrtNativeData *d=&data[i];
    if (!hcrt_native_data_supported(d)) return 0;
    end=hcrt_native_align(end,d->align);
    if (end>HCRT_NATIVE_MAX_IMAGE || d->size>HCRT_NATIVE_MAX_IMAGE-end) return 0;
    offset[i]=end;
    if (d->kind==HCRT_NATIVE_ABS64 &&
        !hcrt_native_note(&img,HCRT_NATIVE_FIXUP_ABS64,end,d)) return 0;
    end+=d->size;
  }
  img.size=hcrt_native_align(end,16);
  if (img.size>HCRT_NATIVE_MAX_IMAGE) return 0;
  for (size_t i=0; i<relocs->count; ++i) {
    const AirReloc *r=&relocs->items[i];
    if (r->id>=ndata || r->count) return 0;
    const HcrtNativeData *d=&data[r->id];
    switch (r->kind) {
    case AIR_RELOC_X64_DATA:
      if (!hcrt_native_x64_address_site(code->bytes,code->size,r->site) ||
          d->kind==HCRT_NATIVE_SHORT || r->addend<0 || (uint64_t)r->addend>=d->size ||
          (d->kind==HCRT_NATIVE_ABS64 && r->addend) ||
          !hcrt_native_x64_disp32(offset[r->id],r->site,r->addend,&disp[i])) return 0;
      begin[i]=r->site-3;
      break;
    case AIR_RELOC_X64_SHORT_ADDR:
      if (d->kind!=HCRT_NATIVE_SHORT || r->addend ||
          !hcrt_native_x64_address_site(code->bytes,code->size,r->site) ||
          !hcrt_native_note(&img,HCRT_NATIVE_FIXUP_ADDR32,r->site,d)) return 0;
      begin[i]=r->site-3;
      break;
    case AIR_RELOC_X64_SHORT_CALL:
      if (d->kind!=HCRT_NATIVE_SHORT || d->addend || r->addend ||
          !hcrt_native_x64_call_site(code->bytes,code->size,r->site) ||
          !hcrt_native_note(&img,HCRT_NATIVE_FIXUP_CALL32,r->site,d)) return 0;
      begin[i]=r->site-1;
      break;
    default:
      return 0;
    }
    for (size_t j=0; j<i; ++j)
      if (begin[i]<relocs->items[j].site+4 && begin[j]<r->site+4) return 0;
  }

  img.bytes=calloc(1,img.size);
  if (!img.bytes) return 0;
  memcpy(img.bytes,code->bytes,code->size);
  for (unsigned i=0; i<ndata; ++i)
    if (data[i].kind==HCRT_NATIVE_BYTES)
      memcpy(img.bytes+offset[i],data[i].bytes,data[i].size);
  for (size_t i=0; i<relocs->count; ++i)
    if (relocs->items[i].kind==AIR_RELOC_X64_DATA) {
      uint32_t value=(uint32_t)disp[i];
      unsigned at=relocs->items[i].site;
      for (unsigned j=0; j<4; ++j) img.bytes[at+j]=(uint8_t)(value>>(8*j));
    }
  *out=img;
  return 1;
}

static inline AirHcrtRelocKind hcrt_native_fixup_to_lto_kind(HcrtNativeFixupKind k) {
  switch (k) {
  case HCRT_NATIVE_FIXUP_ABS64:  return AIR_HCRT_RELOC_ABS64;
  case HCRT_NATIVE_FIXUP_CALL32: return AIR_HCRT_RELOC_CALL32;
  case HCRT_NATIVE_FIXUP_ADDR32: return AIR_HCRT_RELOC_ADDR32;
  default:                       return AIR_HCRT_RELOC_NONE;
  }
}

/* Record an x64 HcrtNativeImage's symbolic fixups and literal blobs into an
 * AirHcrtLtoModule so cross-unit linking no longer depends on legacy
 * AIWNIOS_IMPORT_SYMS runtime patching. */
static inline int hcrt_native_export_to_lto(AirHcrtLtoModule *mod, uint32_t unit,
                                            const char *from_sym,
                                            const HcrtNativeImage *image,
                                            const HcrtNativeData *data,
                                            unsigned ndata) {
  if (!mod || !image || !from_sym) return 0;
  for (unsigned i = 0; i < ndata; ++i) {
    if (data && data[i].kind == HCRT_NATIVE_BYTES && data[i].bytes && data[i].size) {
      if (air_hcrt_lto_add_blob(mod, unit, from_sym, data[i].bytes,
                                data[i].size, data[i].align) == AIR_HCRT_LTO_NO_INDEX)
        return 0;
    }
  }
  for (unsigned i = 0; i < image->nfixups; ++i) {
    const HcrtNativeFixup *f = &image->fixup[i];
    if (!air_hcrt_lto_add_reloc(mod, unit, from_sym, f->name,
                                hcrt_native_fixup_to_lto_kind(f->kind),
                                f->site, f->addend))
      return 0;
  }
  return 1;
}

#endif
