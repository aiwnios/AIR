#ifndef AIR_C23_NATIVE_LTO_ELF_H
#define AIR_C23_NATIVE_LTO_ELF_H
/* Linux x86-64 ELF64 relocatables only. The artifact is non-allocatable;
 * the normal native link ignores it. No section data is parsed as argv. */
#include <elf.h>
#include <stdbool.h>
#include <sys/types.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define AIR_FULL_ELF_SECTION ".air.full.cir"
#define AIR_FULL_ELF_MAX (8u*1024u*1024u)

static uint64_t air_elf_le(const unsigned char *p, unsigned bytes) {
    uint64_t v=0;
    for (unsigned i=0;i<bytes;i++) v|=(uint64_t)p[i]<<(8*i);
    return v;
}
static bool air_elf_span(uint64_t off,uint64_t len,uint64_t size) {
    return off<=size && len<=size-off;
}
static bool air_elf_read(FILE *f,uint64_t off,void *data,size_t len) {
    return !fseeko(f,(off_t)off,SEEK_SET) && fread(data,1,len,f)==len;
}
/* Returns NULL on success, static diagnostic on rejection. dst must be a
 * private, previously unused scratch path. Unknown/duplicate/non-ELF
 * metadata is never silently treated as a native definition in Full LTO. */
static const char *air_full_elf_extract(const char *src, const char *dst) {
    FILE *f=fopen(src,"rb"),*out=NULL;
    if (!f) return "cannot open relocatable object";
    const char *why="invalid or unsupported ELF64 relocatable";
    unsigned char hdr[64], sh[64];
    char *names=NULL;
    struct stat status;
    if (fstat(fileno(f),&status)||!S_ISREG(status.st_mode)||status.st_size<64 ||
        !air_elf_read(f,0,hdr,sizeof hdr)) goto done;
    uint64_t size=(uint64_t)status.st_size;
    if (memcmp(hdr,"\177ELF\2\1",6)||hdr[EI_VERSION]!=EV_CURRENT||
        air_elf_le(hdr+16,2)!=ET_REL||air_elf_le(hdr+18,2)!=EM_X86_64||
        air_elf_le(hdr+20,4)!=EV_CURRENT||air_elf_le(hdr+52,2)!=sizeof hdr||
        air_elf_le(hdr+58,2)!=sizeof sh) goto done;
    uint64_t table=air_elf_le(hdr+40,8), count=air_elf_le(hdr+60,2);
    uint64_t name_index=air_elf_le(hdr+62,2);
    if (!count||count>=SHN_LORESERVE||!name_index||name_index>=count||
        !air_elf_span(table,count*sizeof sh,size)||
        !air_elf_read(f,table+name_index*sizeof sh,sh,sizeof sh)||
        air_elf_le(sh+4,4)!=SHT_STRTAB) goto done;
    uint64_t name_offset=air_elf_le(sh+24,8), name_len=air_elf_le(sh+32,8);
    if (!name_len||name_len>1024u*1024u||!air_elf_span(name_offset,name_len,size))
        goto done;
    names=malloc((size_t)name_len);
    if(!names){why="out of memory reading ELF section names";goto done;}
    if (!air_elf_read(f,name_offset,names,(size_t)name_len)||names[0]||
        names[name_len-1]) goto done;
    uint64_t payload_offset=0,payload_len=0;
    for (uint64_t i=1;i<count;i++) {
        if (!air_elf_read(f,table+i*sizeof sh,sh,sizeof sh))goto done;
        uint64_t name=air_elf_le(sh,4);
        if (name>=name_len)goto done;
        if (strcmp(names+name,AIR_FULL_ELF_SECTION))continue;
        if (payload_len) {why="duplicate AIR CIR sections";goto done;}
        uint64_t flags=air_elf_le(sh+8,8);
        payload_offset=air_elf_le(sh+24,8);payload_len=air_elf_le(sh+32,8);
        if (air_elf_le(sh+4,4)!=SHT_PROGBITS||(flags&~(uint64_t)SHF_EXCLUDE)||
            !payload_len||payload_len>AIR_FULL_ELF_MAX||
            !air_elf_span(payload_offset,payload_len,size)) {
            why="invalid AIR CIR section bounds, flags, or size";goto done;
        }
    }
    if (!payload_len) {why="no AIR CIR section (expected an AIR Full LTO object)";goto done;}
    out=fopen(dst,"wbx");
    if (!out) {why="cannot create private CIR input";goto done;}
    unsigned char chunk[16384];
    why="cannot copy AIR CIR section";
    for (uint64_t left=payload_len,off=payload_offset;left;) {
        size_t n=left>sizeof chunk?sizeof chunk:(size_t)left;
        if (!air_elf_read(f,off,chunk,n)||fwrite(chunk,1,n,out)!=n)goto done;
        off+=n;left-=n;
    }
    why=NULL;
done:
    if (out) {
        if (fclose(out)&&!why)why="cannot close extracted CIR section";
        if (why)unlink(dst);
    }
    free(names);fclose(f);return why;
}
#endif
