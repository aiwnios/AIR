#ifndef ASSEMBLAIR_TARGET_SCAN_H
#define ASSEMBLAIR_TARGET_SCAN_H
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct { const char *p; } AsmScan;
static inline void asm_space(AsmScan *s) {
    while (*s->p==' ' || *s->p=='\t') ++s->p;
}
static inline bool asm_take(AsmScan *s, char ch) {
    asm_space(s);
    if (*s->p!=ch) return false;
    ++s->p;
    return true;
}
static inline bool asm_done(AsmScan *s) {
    asm_space(s);
    return !*s->p;
}
static inline bool asm_word(AsmScan *s, char word[16]) {
    asm_space(s);
    unsigned n=0;
    for (;;) {
        char c=*s->p;
        if (c>='A' && c<='Z') c=(char)(c-'A'+'a');
        if ((c<'a'||c>'z') && (c<'0'||c>'9') && c!='.') break;
        if (n==15) return false;
        word[n++]=c;
        ++s->p;
    }
    word[n]=0;
    return n!=0;
}
static inline bool asm_num(AsmScan *s, bool hash, int64_t *value) {
    asm_space(s);
    if (hash && *s->p=='#') { ++s->p; asm_space(s); }
    const char *p=s->p;
    bool neg=*p=='-';
    if (neg || *p=='+') ++p;
    unsigned base=10, digits=0;
    if (p[0]=='0' && (p[1]=='x'||p[1]=='X')) { base=16; p+=2; }
    uint64_t v=0, limit=(uint64_t)INT64_MAX+neg;
    for (;; ++p) {
        char c=*p;
        unsigned d=c>='0'&&c<='9'?(unsigned)(c-'0'):
                   c>='a'&&c<='f'?(unsigned)(c-'a'+10):
                   c>='A'&&c<='F'?(unsigned)(c-'A'+10):16;
        if (d>=base) break;
        if (v>(limit-d)/base) return false;
        v=v*base+d;
        ++digits;
    }
    if (!digits) return false;
    *value=neg?(v==limit?INT64_MIN:-(int64_t)v):(int64_t)v;
    s->p=p;
    return true;
}
static inline int asm_regnum(const char *s, char prefix, int max) {
    if (*s++!=prefix || *s<'0' || *s>'9') return -1;
    int n=*s++-'0';
    if (*s>='0' && *s<='9' && n!=0) n=n*10+(*s++-'0');
    return *s || n>max?-1:n;
}
static inline bool asm_range(int64_t v, unsigned bits, int align) {
    int64_t half=INT64_C(1)<<(bits-1);
    return v>=-half && v<half && v%align==0;
}
static inline bool asm_label(AsmScan *s, char out[256]) {
    const char *saved=s->p;
    asm_space(s);
    const char *p=s->p;
    unsigned char c0=(unsigned char)*p;
    bool head=(c0>='a'&&c0<='z')||(c0>='A'&&c0<='Z')||c0=='_'||c0=='.';
    if (!head) { s->p=saved; return false; }
    char tmp[256];
    unsigned n=0;
    tmp[n++]=(char)c0;
    ++p;
    for (;;) {
        unsigned char c=(unsigned char)*p;
        bool ok=(c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
                c=='_'||c=='.'||c=='$';
        if (!ok) break;
        if (n==255) { s->p=saved; return false; }
        tmp[n++]=(char)c;
        ++p;
    }
    if (n==1 && tmp[0]=='.') { s->p=saved; return false; }
    tmp[n]=0;
    memcpy(out,tmp,n+1);
    s->p=p;
    return true;
}
#endif
