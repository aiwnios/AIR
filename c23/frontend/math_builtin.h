#ifndef AIR_C23_MATH_BUILTIN_H
#define AIR_C23_MATH_BUILTIN_H
#include <string.h>

/* Hosted math entry points with same-precision real arguments/results.
   The target's libm controls rounding, traps and errno as for a normal call. */
static inline unsigned fe_math_builtin(const char *spelling,unsigned *width){
    static const char *const names[]={"log","log2","log10","nextafter"};
    if(strncmp(spelling,"__builtin_",10))return 0;
    const char *s=spelling+10;
    for(unsigned i=0;i<sizeof names/sizeof(*names);i++){
        size_t n=strlen(names[i]);
        if(strncmp(s,names[i],n))continue;
        const char *suffix=s+n;
        unsigned bits=!*suffix?64:suffix[0]=='f'&&!suffix[1]?32:suffix[0]=='l'&&!suffix[1]?80:0;
        if(!bits)continue;
        if(width)*width=bits;
        return i==3?2:1;
    }
    return 0;
}
#endif
