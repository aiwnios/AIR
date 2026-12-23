#ifndef AIR_C23_OVERFLOW_BUILTIN_H
#define AIR_C23_OVERFLOW_BUILTIN_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

typedef enum { C_OV_ADD, C_OV_SUB, C_OV_MUL } CirOverflow;

/* Type-generic GNU overflow checks keep the original mathematical operand
   types. Typed GCC aliases are ordinary conversions to their explicit
   prototype's arithmetic type, e.g. saddl takes two long arguments. */
static inline bool overflow_name(const char *spelling,CirOverflow *operation,
                          unsigned *type_rank,bool *unsigned_type){
    const char prefix[]="__builtin_";
    if(strncmp(spelling,prefix,sizeof(prefix)-1))return false;
    const char *name=spelling+sizeof(prefix)-1;

    bool typed=*name=='s'||*name=='u';
    /* Generic sub_overflow starts with s too. */
    if(!strncmp(name,"sub_",4))typed=false;
    bool unsigned_alias=typed&&*name=='u';
    if(typed)++name;
    CirOverflow op;
    if(!strncmp(name,"add",3))op=C_OV_ADD;
    else if(!strncmp(name,"sub",3))op=C_OV_SUB;
    else if(!strncmp(name,"mul",3))op=C_OV_MUL;
    else return false;
    name+=3;
    unsigned rank=3;
    while(typed&&*name=='l'){++rank;++name;}
    if(rank>5||strcmp(name,"_overflow"))return false;
    if(operation)*operation=op;
    if(type_rank)*type_rank=typed?rank:0;
    if(unsigned_type)*unsigned_type=unsigned_alias;
    return true;
}
static inline bool fe_overflow_builtin(const char *name){return overflow_name(name,NULL,NULL,NULL);}

#endif
