#define _POSIX_C_SOURCE 200809L
#include "native_lto_elf.h"

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Stamp and CIR are non-allocatable. Only an explicit AIR optimizing link
 * reads them; a native linker continues to see the ordinary ELF object. */
typedef struct { uint64_t off,len; } Range;
typedef struct { Range cir,stamp; } LtoSections;
enum { ELF_HEADER=64, ELF_SECTION=64, MAX_NAMES=1024*1024, COPY_CHUNK=16384 };

static uint64_t le(const unsigned char *p,unsigned n) {
    uint64_t v=0;
    for(unsigned i=0;i<n;++i)v|=(uint64_t)p[i]<<(8*i);
    return v;
}
static bool span(Range r,uint64_t size) {
    return r.off<=size&&r.len<=size-r.off;
}
static bool intersects(Range a,Range b) {
    if(!a.len||!b.len)return false;
    return a.off<=b.off?b.off-a.off<a.len:a.off-b.off<b.len;
}
static bool read_at(FILE *f,uint64_t off,void *buf,size_t n) {
    return !fseeko(f,(off_t)off,SEEK_SET)&&fread(buf,1,n,f)==n;
}
static bool write_at(FILE *f,uint64_t off,const void *buf,size_t n) {
    return !fseeko(f,(off_t)off,SEEK_SET)&&fwrite(buf,1,n,f)==n&&!fflush(f);
}
static Range section_range(const unsigned char *s) {
    return (Range){le(s+24,8),le(s+32,8)};
}
static bool object_header(const unsigned char *hdr) {
    return !memcmp(hdr,"\177ELF\2\1",6)&&hdr[EI_VERSION]==EV_CURRENT&&
           le(hdr+16,2)==ET_REL&&le(hdr+18,2)==EM_X86_64&&le(hdr+20,4)==EV_CURRENT&&
           !le(hdr+32,8)&&!le(hdr+56,2)&&le(hdr+52,2)==ELF_HEADER&&
           le(hdr+58,2)==ELF_SECTION;
}
static const char *sections(FILE *f,LtoSections *out) {
    const char *why="invalid or unsupported ELF64 relocatable";
    unsigned char hdr[ELF_HEADER],sh[ELF_SECTION];
    char *names=NULL;
    struct stat status;
    if(fstat(fileno(f),&status)||!S_ISREG(status.st_mode)||status.st_size<ELF_HEADER||
       !read_at(f,0,hdr,sizeof hdr))return why;
    uint64_t size=(uint64_t)status.st_size;
    if(!object_header(hdr))return why;
    uint64_t count=le(hdr+60,2),name_index=le(hdr+62,2);
    Range table={le(hdr+40,8),count*ELF_SECTION};
    if(!count||count>=SHN_LORESERVE||!name_index||name_index>=count||
       !span(table,size)||!read_at(f,table.off+name_index*ELF_SECTION,sh,sizeof sh)||
       le(sh+4,4)!=SHT_STRTAB)return why;
    Range strings=section_range(sh);
    if(!strings.len||strings.len>MAX_NAMES||!span(strings,size))return why;
    names=malloc((size_t)strings.len);
    if(!names)return "out of memory reading ELF section names";
    if(!read_at(f,strings.off,names,(size_t)strings.len)||names[0]||names[strings.len-1])goto done;
    uint64_t stamp_index=0;
    for(uint64_t i=1;i<count;++i) {
        if(!read_at(f,table.off+i*ELF_SECTION,sh,sizeof sh))goto done;
        uint64_t name=le(sh,4);
        if(name>=strings.len)goto done;
        uint64_t type=le(sh+4,4),flags=le(sh+8,8);
        Range section=section_range(sh);
        if(!strcmp(names+name,AIR_FULL_ELF_SECTION)) {
            if(out->cir.len){why="duplicate AIR CIR sections";goto done;}
            if(type!=SHT_PROGBITS||(flags&~(uint64_t)SHF_EXCLUDE)||
               !section.len||section.len>AIR_FULL_ELF_MAX||!span(section,size)) {
                why="invalid AIR CIR section bounds, flags, or size";goto done;
            }
            out->cir=section;
        } else if(!strcmp(names+name,AIR_FULL_ELF_STAMP_SECTION)) {
            if(stamp_index){why="duplicate AIR LTO integrity stamps";goto done;}
            if(type!=SHT_PROGBITS||flags!=SHF_EXCLUDE||
               section.len!=AIR_FULL_ELF_STAMP_SIZE||!span(section,size)) {
                why="invalid AIR LTO integrity stamp";goto done;
            }
            stamp_index=i;
            out->stamp=section;
        }
    }
    if(!out->cir.len){why="no AIR CIR section (expected an AIR Full LTO object)";goto done;}
    if(!stamp_index){why="missing AIR LTO integrity stamp; recompile the object";goto done;}
    why="AIR LTO integrity stamp overlaps another ELF region";
    if(intersects(out->stamp,(Range){0,ELF_HEADER})||intersects(out->stamp,table))goto done;
    for(uint64_t i=1;i<count;++i) {
        if(i==stamp_index)continue;
        if(!read_at(f,table.off+i*ELF_SECTION,sh,sizeof sh))goto done;
        if(le(sh+4,4)!=SHT_NOBITS&&intersects(out->stamp,section_range(sh)))goto done;
    }
    why=NULL;
done:
    free(names);
    return why;
}

/* Invoke the existing checksum utility on standard input, not on a
 * user-controlled filename. The bytes are from a private file. */
static int nibble(unsigned char c) {
    return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1;
}
static bool checksum(FILE *f,unsigned char digest[AIR_FULL_ELF_STAMP_SIZE]) {
    int channel[2];
    if(fseeko(f,0,SEEK_SET)||fflush(f)||pipe(channel))return false;
    pid_t pid=fork();
    if(pid==0) {
        int input=fileno(f);
        close(channel[0]);
        if(dup2(input,STDIN_FILENO)<0||dup2(channel[1],STDOUT_FILENO)<0||
           fcntl(STDIN_FILENO,F_SETFD,0)<0)_exit(126);
        if(input>STDOUT_FILENO)close(input);
        if(channel[1]>STDOUT_FILENO)close(channel[1]);
        execlp("sha256sum","sha256sum",(char *)NULL);
        _exit(127);
    }
    close(channel[1]);
    if(pid<0){close(channel[0]);return false;}
    unsigned char line[69];
    size_t n=0;
    while(n<sizeof line) {
        ssize_t got=read(channel[0],line+n,sizeof line-n);
        if(got<0&&errno==EINTR)continue;
        if(got<=0)break;
        n+=(size_t)got;
    }
    close(channel[0]);
    int status;
    pid_t waited;
    do {waited=waitpid(pid,&status,0);} while(waited<0&&errno==EINTR);
    if(waited!=pid||!WIFEXITED(status)||WEXITSTATUS(status)||n!=68||memcmp(line+64,"  -\n",4))
        return false;
    for(size_t i=0;i<AIR_FULL_ELF_STAMP_SIZE;++i) {
        int hi=nibble(line[2*i]),lo=nibble(line[2*i+1]);
        if(hi<0||lo<0)return false;
        digest[i]=(unsigned char)((hi<<4)|lo);
    }
    return true;
}

const char *air_lto_elf_placeholder(const char *dst) {
    static const unsigned char zero[AIR_FULL_ELF_STAMP_SIZE]={0};
    FILE *f=fopen(dst,"wbx");
    if(!f)return "cannot create private AIR LTO stamp placeholder";
    bool ok=fwrite(zero,1,sizeof zero,f)==sizeof zero;
    if(fclose(f)||!ok)return "cannot write private AIR LTO stamp placeholder";
    return NULL;
}
const char *air_lto_elf_seal(const char *obj) {
    static const unsigned char zero[AIR_FULL_ELF_STAMP_SIZE]={0};
    unsigned char slot[AIR_FULL_ELF_STAMP_SIZE],digest[AIR_FULL_ELF_STAMP_SIZE];
    FILE *f=fopen(obj,"r+b");
    if(!f)return "cannot open private AIR LTO object for stamping";
    LtoSections s={0};
    const char *why=sections(f,&s);
    if(!why) {
        if(!read_at(f,s.stamp.off,slot,sizeof slot)||memcmp(slot,zero,sizeof slot))
            why="AIR LTO integrity stamp placeholder is not zero";
        else if(!checksum(f,digest))
            why="cannot checksum AIR LTO object (requires sha256sum)";
        else if(!write_at(f,s.stamp.off,digest,sizeof digest))
            why="cannot write AIR LTO integrity stamp";
    }
    if(fclose(f)&&!why)why="cannot close stamped AIR LTO object";
    return why;
}

/* Verify the exact bytes that are parsed below, even if the original object
 * is edited concurrently. The mutable copy never leaves tmpfile's fd. */
static const char *snapshot(const char *src,FILE **out) {
    int fd=open(src,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)return "cannot open relocatable object";
    struct stat st;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<ELF_HEADER) {
        close(fd);return "invalid or unsupported ELF64 relocatable";
    }
    FILE *in=fdopen(fd,"rb");
    if(!in){close(fd);return "cannot read relocatable object";}
    unsigned char hdr[ELF_HEADER];
    if(fread(hdr,1,sizeof hdr,in)!=sizeof hdr||!object_header(hdr)) {
        fclose(in);return "invalid or unsupported ELF64 relocatable";
    }
    FILE *f=tmpfile();
    if(!f){fclose(in);return "cannot create private AIR LTO object snapshot";}
    unsigned char buf[COPY_CHUNK];
    bool ok=fwrite(hdr,1,sizeof hdr,f)==sizeof hdr;
    for(uint64_t left=(uint64_t)st.st_size-sizeof hdr;ok&&left;) {
        size_t n=left>sizeof buf?sizeof buf:(size_t)left;
        if(fread(buf,1,n,in)!=n||fwrite(buf,1,n,f)!=n){ok=false;break;}
        left-=n;
    }
    if(fgetc(in)!=EOF||ferror(in))ok=false;
    if(fclose(in)||fflush(f))ok=false;
    if(!ok){fclose(f);return "cannot snapshot AIR LTO object";}
    *out=f;
    return NULL;
}
const char *air_full_elf_extract(const char *src,const char *dst) {
    static const unsigned char zero[AIR_FULL_ELF_STAMP_SIZE]={0};
    unsigned char slot[AIR_FULL_ELF_STAMP_SIZE],digest[AIR_FULL_ELF_STAMP_SIZE];
    FILE *f=NULL,*out=NULL;
    const char *why=snapshot(src,&f);
    if(why)return why;
    LtoSections s={0};
    why=sections(f,&s);
    if(why)goto done;
    why="cannot checksum AIR LTO object (requires sha256sum)";
    if(!read_at(f,s.stamp.off,slot,sizeof slot)||!write_at(f,s.stamp.off,zero,sizeof zero)||
       !checksum(f,digest))goto done;
    why="AIR LTO object integrity mismatch; recompile the object";
    if(memcmp(slot,digest,sizeof digest))goto done;
    why="cannot create private CIR input";
    out=fopen(dst,"wbx");
    if(!out)goto done;
    unsigned char buf[COPY_CHUNK];
    why="cannot copy AIR CIR section";
    for(uint64_t left=s.cir.len,off=s.cir.off;left;) {
        size_t n=left>sizeof buf?sizeof buf:(size_t)left;
        if(!read_at(f,off,buf,n)||fwrite(buf,1,n,out)!=n)goto done;
        off+=n;left-=n;
    }
    why=NULL;
done:
    if(out) {
        if(fclose(out)&&!why)why="cannot close extracted CIR section";
        if(why)unlink(dst);
    }
    fclose(f);
    return why;
}
