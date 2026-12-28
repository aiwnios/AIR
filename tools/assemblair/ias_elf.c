/* Native object boundary: independent of instruction selection and of host
   ABI struct layout/byte order. ELF64/AMD64 uses RELA (explicit addends). */
#include "ias_elf.h"
#include "ias_elf_wire.h"
#include <stdlib.h>
#include <string.h>

enum { EH = 64, SH = 64, SY = 24, RE = 24 };
typedef struct {
    unsigned char *p;
    size_t n, cap;
} Bytes;
typedef struct {
    uint32_t name, type, link, info;
    uint64_t flags, align, entsize, size, offset;
    const unsigned char *data;
} Section;

static void put16(unsigned char *p, uint16_t x) {
    p[0] = (unsigned char)x; p[1] = (unsigned char)(x >> 8);
}
static void put32(unsigned char *p, uint32_t x) {
    put16(p, (uint16_t)x); put16(p + 2, (uint16_t)(x >> 16));
}
static void put64(unsigned char *p, uint64_t x) {
    put32(p, (uint32_t)x); put32(p + 4, (uint32_t)(x >> 32));
}
static int addstr(Bytes *b, const char *prefix, const char *s, uint32_t *off) {
    size_t a = strlen(prefix), n = strlen(s), need, cap;
    unsigned char *q;
    if (b->n >= UINT32_MAX || a >= UINT32_MAX - b->n ||
        n >= UINT32_MAX - b->n - a) return -1;
    need = b->n + a + n + 1;
    if (need > b->cap) {
        cap = b->cap < 64 ? 64 : b->cap;
        while (cap < need) cap = cap > SIZE_MAX / 2 ? need : cap * 2;
        q = realloc(b->p, cap);
        if (!q) return -1;
        b->p = q; b->cap = cap;
    }
    *off = (uint32_t)b->n;
    memcpy(b->p + b->n, prefix, a);
    memcpy(b->p + b->n + a, s, n + 1);
    b->n = need;
    return 0;
}
static int align_up(uint64_t *at, uint64_t align) {
    uint64_t mask = align > 1 ? align - 1 : 0;
    if (*at > UINT64_MAX - mask) return -1;
    *at = (*at + mask) & ~mask;
    return 0;
}
static int pad(FILE *out, uint64_t n) {
    static const unsigned char zero[4096] = {0};
    while (n) {
        size_t k = n > sizeof zero ? sizeof zero : (size_t)n;
        if (fwrite(zero, 1, k, out) != k) return -1;
        n -= k;
    }
    return 0;
}
static int section_type(uint32_t t) {
    return t == SHT_PROGBITS || t == SHT_NOBITS || t == SHT_NOTE ||
           t == SHT_INIT_ARRAY || t == SHT_FINI_ARRAY || t == SHT_PREINIT_ARRAY ||
           t == SHT_RISCV_ATTRIBUTES;
}
/* Supported static relocation field widths. Reject rather than claiming
   support for a relocation whose in-section field we cannot validate. */
static int reloc_width(uint32_t t) {
    switch (t) {
    case R_X86_64_NONE: case R_X86_64_TLSDESC_CALL: return 0;
    case R_X86_64_8: case R_X86_64_PC8: return 1;
    case R_X86_64_16: case R_X86_64_PC16: return 2;
    case R_X86_64_32: case R_X86_64_32S: case R_X86_64_PC32:
    case R_X86_64_GOT32: case R_X86_64_PLT32: case R_X86_64_GOTPCREL:
    case R_X86_64_TLSGD: case R_X86_64_TLSLD: case R_X86_64_DTPOFF32:
    case R_X86_64_GOTTPOFF: case R_X86_64_TPOFF32: case R_X86_64_GOTPC32:
    case R_X86_64_SIZE32: case R_X86_64_GOTPC32_TLSDESC:
    case R_X86_64_GOTPCRELX: case R_X86_64_REX_GOTPCRELX: return 4;
    case R_X86_64_64: case R_X86_64_PC64: case R_X86_64_DTPMOD64:
    case R_X86_64_DTPOFF64: case R_X86_64_TPOFF64: case R_X86_64_GOTOFF64:
    case R_X86_64_GOT64: case R_X86_64_GOTPCREL64: case R_X86_64_GOTPC64:
    case R_X86_64_GOTPLT64: case R_X86_64_PLTOFF64: case R_X86_64_SIZE64: return 8;
    default: return -1;
    }
}

static int reloc_info(const struct IasElfTarget *target, uint32_t type,
                      int *out_width, uint64_t *out_align, const char **out_msg) {
    switch (target->machine) {
    case EM_X86_64: {
        int w = reloc_width(type);
        if (w < 0) { *out_msg = "unsupported AMD64 relocation"; return -1; }
        *out_width = w; *out_align = 1;
        return 0;
    }
    case EM_AARCH64:
        switch (type) {
        case R_AARCH64_ABS64: case R_AARCH64_PREL64:
            *out_width = 8; *out_align = 1; return 0;
        case R_AARCH64_ABS32: case R_AARCH64_PREL32:
            *out_width = 4; *out_align = 1; return 0;
        case R_AARCH64_ABS16: case R_AARCH64_PREL16:
            *out_width = 2; *out_align = 1; return 0;
        case R_AARCH64_ADR_PREL_LO21: case R_AARCH64_ADR_PREL_PG_HI21:
        case R_AARCH64_ADD_ABS_LO12_NC: case R_AARCH64_LDST8_ABS_LO12_NC:
        case R_AARCH64_LDST16_ABS_LO12_NC: case R_AARCH64_LDST32_ABS_LO12_NC:
        case R_AARCH64_LDST64_ABS_LO12_NC: case R_AARCH64_TSTBR14:
        case R_AARCH64_CONDBR19: case R_AARCH64_JUMP26: case R_AARCH64_CALL26:
            *out_width = 4; *out_align = 4;
            return 0;
        }
        *out_msg = "unsupported AArch64 relocation";
        return -1;
    case EM_RISCV:
        switch (type) {
        case R_RISCV_64:
            *out_width = 8; *out_align = 1; return 0;
        case R_RISCV_32:
            *out_width = 4; *out_align = 1; return 0;
        case R_RISCV_CALL: case R_RISCV_CALL_PLT:
            *out_width = 8;
            *out_align = (target->flags & EF_RISCV_RVC) ? 2 : 4;
            return 0;
        case R_RISCV_BRANCH: case R_RISCV_JAL: case R_RISCV_PCREL_HI20:
        case R_RISCV_PCREL_LO12_I: case R_RISCV_PCREL_LO12_S:
        case R_RISCV_HI20: case R_RISCV_LO12_I: case R_RISCV_LO12_S:
            *out_width = 4;
            *out_align = (target->flags & EF_RISCV_RVC) ? 2 : 4;
            return 0;
        case R_RISCV_ALIGN:
            *out_width = 0; *out_align = 1;
            return 0;
        case R_RISCV_ADD8: case R_RISCV_SUB8:
            *out_width = 1; *out_align = 1; return 0;
        case R_RISCV_ADD16: case R_RISCV_SUB16:
            *out_width = 2; *out_align = 1; return 0;
        case R_RISCV_ADD32: case R_RISCV_SUB32:
            *out_width = 4; *out_align = 1; return 0;
        case R_RISCV_ADD64: case R_RISCV_SUB64:
            *out_width = 8; *out_align = 1; return 0;
        case R_RISCV_32_PCREL:
            *out_width = 4; *out_align = 1; return 0;
        }
        *out_msg = "unsupported RISC-V relocation";
        return -1;
    default:
        *out_msg = "ELF relocations unsupported for target machine";
        return -1;
    }
}

static int validate_target(const struct IasElfTarget *t, const char **msg) {
    if (!t) { *msg = "missing ELF target"; return -1; }
    if ((t->osabi != ELFOSABI_NONE && t->osabi != ELFOSABI_GNU) || t->abi_version != 0) {
        *msg = "unsupported ELF OS/ABI";
        return -1;
    }
    switch (t->machine) {
    case EM_X86_64:
    case EM_AARCH64:
        if (t->flags != 0) { *msg = "unsupported ELF header flags"; return -1; }
        return 0;
    case EM_RISCV:
        if ((t->flags & ~(uint32_t)(EF_RISCV_RVC | EF_RISCV_FLOAT_ABI)) != 0) {
            *msg = "unsupported ELF header flags";
            return -1;
        }
        return 0;
    default:
        *msg = "unsupported ELF machine";
        return -1;
    }
}

int ias_elf_write_groups(FILE *out, const struct IasElfTarget *target,
                     const struct IasElfSection *secs, size_t ns,
                     const struct IasElfSymbol *syms, size_t ny,
                     const struct IasElfReloc *rels, size_t nr,
                     const struct IasElfGroupMember *members,size_t nmembers,
                     char *error, size_t cap) {
    Section *sh = NULL;
    uint32_t *map = NULL;
    size_t *count = NULL;
    uint32_t *group_for_sec=NULL,*group_sig=NULL,*rel_index=NULL;
    size_t *group_count=NULL;
    unsigned char *group_buf=NULL;
    size_t ngroups=0;
    unsigned char *symbuf = NULL, *relbuf = NULL;
    Bytes st = {0}, names = {0};
    uint32_t tmp, si, yi, ni, locals = 1, li = 1, gi;
    size_t nsec = 1, cursor = 0;
    uint64_t at, shtab;
    const char *msg = NULL;
    unsigned char eh[EH] = {0};
#define FAIL(m) do { msg = (m); goto done; } while (0)
    if (!out || (ns && !secs) || (ny && !syms) || (nr && !rels))
        FAIL("missing ELF input");
    if (validate_target(target, &msg) != 0) goto done;
    if (ns >= SHN_LORESERVE - 3 || ny >= UINT32_MAX || ny >= SIZE_MAX / SY ||
        nr > SIZE_MAX / RE) FAIL("ELF input too large");
    map = calloc(ny ? ny : 1, sizeof *map);
    count = calloc(ns ? ns : 1, sizeof *count);
    symbuf = calloc(ny + 1, SY);
    relbuf = nr ? malloc(nr * RE) : NULL;
    if (!map || !count || !symbuf || (nr && !relbuf)) FAIL("out of memory");
    if (addstr(&st, "", "", &tmp) || addstr(&names, "", "", &tmp)) FAIL("ELF name table exhausted");
    for (size_t i = 0; i < nr; ++i) {
        const struct IasElfReloc *r = rels + i;
        if (r->section >= ns || r->symbol >= ny) FAIL("invalid ELF relocation index");
        const struct IasElfSection *s = secs + r->section;
        int w = 0;
        uint64_t ralign = 1;
        const char *rmsg = NULL;
        if (reloc_info(target, r->type, &w, &ralign, &rmsg) != 0) FAIL(rmsg);
        if (w && r->width && (uint64_t)r->width != (uint64_t)w)
            FAIL("ELF relocation width does not match its field");
        if (s->type == SHT_NOBITS || r->offset > s->size ||
            (uint64_t)w > s->size - r->offset) FAIL("ELF relocation outside section");
        if (ralign > 1 && (r->offset % ralign) != 0) FAIL("misaligned ELF relocation");
        if (!count[r->section]++) ++nsec;
    }
    if(nmembers){
        if(!members||nmembers>ns)FAIL("invalid ELF group member count");
        group_for_sec=calloc(ns,sizeof *group_for_sec);
        group_sig=calloc(nmembers,sizeof *group_sig);
        group_count=calloc(nmembers,sizeof *group_count);
        rel_index=calloc(ns,sizeof *rel_index);
        if(!group_for_sec||!group_sig||!group_count||!rel_index)FAIL("out of memory");
        for(size_t i=0;i<nmembers;++i){
            uint32_t sec=members[i].section,sig=members[i].signature;
            if(sec>=ns||sig>=ny||group_for_sec[sec]||
               !(secs[sec].flags&SHF_GROUP)||syms[sig].section<0)
                FAIL("invalid ELF COMDAT membership or signature");
            size_t g=0;
            while(g<ngroups&&group_sig[g]!=sig)++g;
            if(g==ngroups){group_sig[ngroups++]=sig;group_count[g]=1;}
            group_for_sec[sec]=(uint32_t)g+1;
            group_count[g]+=1+(count[sec]!=0);
        }
        group_buf=calloc(ngroups+2*nmembers,4);
        if(!group_buf)FAIL("out of memory");
        nsec+=ngroups;
    }
    nsec += ns + 3;
    if (nsec >= SHN_LORESERVE) FAIL("extended ELF section numbering unsupported");
    sh = calloc(nsec, sizeof *sh);
    if (!sh) FAIL("out of memory");
    si = (uint32_t)(nsec - 3); yi = si + 1; ni = si + 2;
    /* ELF requires a group header to precede every member header. Keep
       zero-based producer section numbers private; translate here. */
    uint32_t section_base=(uint32_t)ngroups+1;
    uint32_t nextrel = section_base+(uint32_t)ns;
    for (size_t i = 0; i < ns; ++i) {
        const struct IasElfSection *s = secs + i;
        Section *d = sh + section_base + i;
        if (!s->name || !*s->name || !section_type(s->type) ||
            (s->align && (s->align & (s->align - 1))) ||
            (s->flags & (SHF_LINK_ORDER | SHF_INFO_LINK | SHF_COMPRESSED)) ||
            (!!(s->flags&SHF_GROUP)!=!!(group_for_sec&&group_for_sec[i])) ||
            ((s->flags & SHF_MERGE) && !s->entsize) ||
            (s->entsize && s->size % s->entsize) ||
            (s->type != SHT_NOBITS && (s->size > SIZE_MAX || (s->size && !s->data))))
            FAIL("invalid or unsupported ELF section");
        if (addstr(&names, "", s->name, &d->name)) FAIL("ELF section names exhausted");
        d->type = s->type; d->flags = s->flags; d->align = s->align;
        d->entsize = s->entsize; d->data = s->data; d->size = s->size;
        if (count[i]) {
            if(rel_index)rel_index[i]=nextrel;
            d = sh + nextrel++;
            if (addstr(&names, ".rela", s->name, &d->name)) FAIL("ELF section names exhausted");
            d->type = SHT_RELA; d->flags = SHF_INFO_LINK | (s->flags&SHF_GROUP); d->align = 8; d->entsize = RE;
            d->link = si; d->info = section_base + (uint32_t)i;
            d->data = relbuf + cursor * RE; d->size = count[i] * RE;
            size_t start = cursor;
            cursor += count[i];
            count[i] = start; /* next write index within contiguous relbuf */
        }
    }
    for (size_t i = 0; i < ny; ++i) if (syms[i].bind == STB_LOCAL) ++locals;
    gi = locals;
    for (size_t i = 0; i < ny; ++i) {
        const struct IasElfSymbol *s = syms + i;
        uint16_t section;
        uint32_t name = 0;
        if ((s->bind != STB_LOCAL && s->bind != STB_GLOBAL && s->bind != STB_WEAK) ||
            s->type > 15 || s->visibility > STV_PROTECTED) FAIL("invalid ELF symbol attributes");
        if (s->section >= 0 && (size_t)s->section < ns) section = (uint16_t)(s->section + section_base);
        else if (s->section == IAS_ELF_UNDEF) section = SHN_UNDEF;
        else if (s->section == IAS_ELF_ABS) section = SHN_ABS;
        else if (s->section == IAS_ELF_COMMON) section = SHN_COMMON;
        else FAIL("invalid ELF symbol section");
        if (s->type == STT_SECTION && (s->bind != STB_LOCAL || s->section < 0))
            FAIL("invalid ELF section symbol");
        if (s->name && *s->name) {
            if (addstr(&st, "", s->name, &name)) FAIL("ELF symbol names exhausted");
        } else if (s->type != STT_SECTION) FAIL("unnamed ELF symbol");
        map[i] = s->bind == STB_LOCAL ? li++ : gi++;
        unsigned char *p = symbuf + (size_t)map[i] * SY;
        put32(p, name); p[4] = ELF64_ST_INFO(s->bind, s->type); p[5] = s->visibility;
        put16(p + 6, section); put64(p + 8, s->value); put64(p + 16, s->size);
    }
    size_t group_cursor=0;
    for(size_t g=0;g<ngroups;++g){
        Section *d=sh+g+1;
        if(addstr(&names,"",".group",&d->name))FAIL("ELF group names exhausted");
        d->type=SHT_GROUP;d->align=4;d->entsize=4;
        d->link=si;d->info=map[group_sig[g]];
        d->data=group_buf+group_cursor*4;d->size=group_count[g]*4;
        unsigned char *p=group_buf+group_cursor*4;
        put32(p,1);p+=4; /* GRP_COMDAT */
        for(size_t j=0;j<ns;++j)if(group_for_sec[j]==g+1){
            put32(p,section_base+(uint32_t)j);p+=4;
            if(rel_index[j]){put32(p,rel_index[j]);p+=4;}
        }
        group_cursor+=group_count[g];
    }
    if(nextrel!=si)FAIL("ELF group section count mismatch");
    for (size_t i = 0; i < nr; ++i) {
        const struct IasElfReloc *r = rels + i;
        unsigned char *p = relbuf + count[r->section]++ * RE;
        put64(p, r->offset); put64(p + 8, ((uint64_t)map[r->symbol] << 32) | r->type);
        put64(p + 16, (uint64_t)r->addend);
    }
    sh[si].type = SHT_SYMTAB; sh[si].align = 8; sh[si].entsize = SY;
    sh[si].data = symbuf; sh[si].size = (ny + 1) * SY;
    sh[si].link = yi; sh[si].info = locals;
    sh[yi].type = sh[ni].type = SHT_STRTAB; sh[yi].align = sh[ni].align = 1;
    if (addstr(&names, "", ".symtab", &sh[si].name) ||
        addstr(&names, "", ".strtab", &sh[yi].name) ||
        addstr(&names, "", ".shstrtab", &sh[ni].name)) FAIL("ELF section names exhausted");
    sh[yi].data = st.p; sh[yi].size = st.n;
    sh[ni].data = names.p; sh[ni].size = names.n;
    at = EH;
    for (size_t i = 1; i < nsec; ++i) {
        Section *s = sh + i;
        s->offset = at;
        if (align_up(&s->offset, s->align)) FAIL("ELF offset overflow");
        if (s->type == SHT_NOBITS) continue; /* logical size consumes no file bytes */
        if (s->size > UINT64_MAX - s->offset) FAIL("ELF section size overflow");
        at = s->offset + s->size;
    }
    if (align_up(&at, 8) || at > UINT64_MAX - nsec * SH) FAIL("ELF table offset overflow");
    shtab = at;
    memcpy(eh, ELFMAG, SELFMAG);
    eh[EI_CLASS] = ELFCLASS64; eh[EI_DATA] = ELFDATA2LSB; eh[EI_VERSION] = EV_CURRENT;
    eh[EI_OSABI] = target->osabi; eh[EI_ABIVERSION] = target->abi_version;
    put16(eh + 16, ET_REL); put16(eh + 18, target->machine); put32(eh + 20, EV_CURRENT);
    put64(eh + 40, shtab); put32(eh + 48, target->flags);
    put16(eh + 52, EH); put16(eh + 58, SH);
    put16(eh + 60, (uint16_t)nsec); put16(eh + 62, (uint16_t)ni);
    if (fwrite(eh, 1, EH, out) != EH) FAIL("ELF write failed");
    at = EH;
    for (size_t i = 1; i < nsec; ++i) {
        const Section *s = sh + i;
        if (s->type == SHT_NOBITS) continue;
        if (pad(out, s->offset - at) ||
            (s->size && fwrite(s->data, 1, (size_t)s->size, out) != s->size))
            FAIL("ELF write failed");
        at = s->offset + s->size;
    }
    if (pad(out, shtab - at)) FAIL("ELF write failed");
    for (size_t i = 0; i < nsec; ++i) {
        const Section *s = sh + i;
        unsigned char p[SH] = {0};
        put32(p, s->name); put32(p + 4, s->type); put64(p + 8, s->flags);
        put64(p + 24, s->offset); put64(p + 32, s->size); put32(p + 40, s->link);
        put32(p + 44, s->info); put64(p + 48, s->align); put64(p + 56, s->entsize);
        if (fwrite(p, 1, SH, out) != SH) FAIL("ELF write failed");
    }
done:
    if (error && cap) snprintf(error, cap, "%s", msg ? msg : "");
    free(map); free(count); free(symbuf); free(relbuf); free(sh);
    free(st.p); free(names.p);
    free(group_for_sec);free(group_sig);free(group_count);free(rel_index);free(group_buf);
    return msg ? -1 : 0;
#undef FAIL
}

int ias_elf_write_ex(FILE *out,const struct IasElfTarget *target,
                     const struct IasElfSection *secs,size_t ns,
                     const struct IasElfSymbol *syms,size_t ny,
                     const struct IasElfReloc *rels,size_t nr,
                     char *error,size_t cap) {
    return ias_elf_write_groups(out,target,secs,ns,syms,ny,rels,nr,NULL,0,error,cap);
}

int ias_elf_write(FILE *out, const struct IasElfSection *secs, size_t ns,
                  const struct IasElfSymbol *syms, size_t ny,
                  const struct IasElfReloc *rels, size_t nr,
                  char *error, size_t cap) {
    static const struct IasElfTarget x64 = { EM_X86_64, ELFOSABI_NONE, 0, 0 };
    return ias_elf_write_ex(out, &x64, secs, ns, syms, ny, rels, nr, error, cap);
}
