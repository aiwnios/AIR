#include <stdio.h>
#include <stddef.h>
#if __has_include(<link.h>)
#include <link.h>
#endif
typedef float V8 __attribute__((vector_size(8)));
typedef float V16 __attribute__((vector_size(16)));
typedef float V32 __attribute__((vector_size(32)));
typedef double V64 __attribute__((vector_size(64)));
typedef float A32 __attribute__((vector_size(32),aligned(16)));
typedef double A64 __attribute__((vector_size(64),aligned(16)));
#define X(T) do { struct S{char c; T v; char d;}; struct T2{char c; T v[2]; char d;}; T local; printf(#T " t=%zu v=%zu f=%zu of=%zu sz=%zu arr=%zu aof=%zu asz=%zu\n",_Alignof(T),__alignof__(local),_Alignof(struct S),offsetof(struct S,v),sizeof(struct S),_Alignof(struct T2),offsetof(struct T2,v),sizeof(struct T2));}while(0)
struct inner { char c; V32 v; char d; };
struct outer { char c; struct inner s; char d; };
struct packed { char c; V32 v; char d; } __attribute__((packed));
#pragma pack(push,8)
struct pragma_packed { char c; V32 v; char d; };
#pragma pack(pop)
static V32 global;
int main(void){
 X(V8);X(V16);X(V32);X(V64);X(A32);X(A64);
 printf("nested %zu %zu %zu %zu %zu %zu %zu\n",
       sizeof(struct inner),_Alignof(struct inner),__alignof__(struct inner),
       sizeof(struct outer),_Alignof(struct outer),offsetof(struct outer,s),
       __alignof__(struct outer));
 printf("packed %zu %zu %zu %zu %zu %zu\n",
       sizeof(struct packed),_Alignof(struct packed),offsetof(struct packed,v),
       sizeof(struct pragma_packed),_Alignof(struct pragma_packed),
       offsetof(struct pragma_packed,v));
 printf("global %zu %zu\n",__alignof__(global),__alignof__(V32));
#if defined(__GLIBC__)
 printf("audit %zu %zu\n",sizeof(La_x86_64_regs),sizeof(La_x86_64_retval));
#endif
}
