#ifndef AIR_C23_ATOMIC_BUILTIN_H
#define AIR_C23_ATOMIC_BUILTIN_H
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* Share the exact supported GNU fetch spellings with __has_builtin. */
static inline const char *fe_gnu_atomic_fetch(const char *name,bool *return_new){
    static const char *const old_names[]={"fetch_add","fetch_sub","fetch_and","fetch_or","fetch_xor","fetch_nand"};
    static const char *const new_names[]={"add_fetch","sub_fetch","and_fetch","or_fetch","xor_fetch","nand_fetch"};
    if(strncmp(name,"__atomic_",9))return NULL;
    name+=9;
    for(size_t i=0;i<sizeof old_names/sizeof *old_names;++i){
        if(!strcmp(name,old_names[i])){
            if(return_new)*return_new=false;
            return old_names[i];
        }
        if(!strcmp(name,new_names[i])){
            if(return_new)*return_new=true;
            return old_names[i];
        }
    }
    return NULL;
}
typedef enum {
    FE_SYNC_FETCH, FE_SYNC_FETCH_NEW, FE_SYNC_VALUE_CAS, FE_SYNC_BOOL_CAS,
    FE_SYNC_EXCHANGE, FE_SYNC_RELEASE, FE_SYNC_FENCE
} FeSyncKind;
typedef struct { const char *name,*op; FeSyncKind kind; unsigned operands; } FeSyncBuiltin;
static inline const FeSyncBuiltin *fe_sync_builtin(const char *name){
    static const FeSyncBuiltin list[]={
        {"fetch_and_add","fetch_add",FE_SYNC_FETCH,2},
        {"fetch_and_sub","fetch_sub",FE_SYNC_FETCH,2},
        {"fetch_and_and","fetch_and",FE_SYNC_FETCH,2},
        {"fetch_and_or","fetch_or",FE_SYNC_FETCH,2},
        {"fetch_and_xor","fetch_xor",FE_SYNC_FETCH,2},
        {"fetch_and_nand","fetch_nand",FE_SYNC_FETCH,2},
        {"add_and_fetch","fetch_add",FE_SYNC_FETCH_NEW,2},
        {"sub_and_fetch","fetch_sub",FE_SYNC_FETCH_NEW,2},
        {"and_and_fetch","fetch_and",FE_SYNC_FETCH_NEW,2},
        {"or_and_fetch","fetch_or",FE_SYNC_FETCH_NEW,2},
        {"xor_and_fetch","fetch_xor",FE_SYNC_FETCH_NEW,2},
        {"nand_and_fetch","fetch_nand",FE_SYNC_FETCH_NEW,2},
        {"val_compare_and_swap","sync_value_cas",FE_SYNC_VALUE_CAS,3},
        {"bool_compare_and_swap","sync_bool_cas",FE_SYNC_BOOL_CAS,3},
        {"lock_test_and_set","exchange",FE_SYNC_EXCHANGE,2},
        {"lock_release","store",FE_SYNC_RELEASE,1},
        {"synchronize","thread_fence",FE_SYNC_FENCE,0},
    };
    if(strncmp(name,"__sync_",7))return NULL;
    name+=7;
    for(size_t i=0;i<sizeof list/sizeof *list;++i)
        if(!strcmp(name,list[i].name))return &list[i];
    return NULL;
}
#endif
