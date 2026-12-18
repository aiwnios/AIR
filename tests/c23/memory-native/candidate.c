#if !__has_builtin(__builtin_memcpy) || !__has_builtin(__builtin_memmove) || \
    !__has_builtin(__builtin_memset) || !__has_builtin(__builtin_memcmp)
#error missing native builtin advertisement
#endif
void *candidate_copy(void *dst,const void *src,unsigned long n){
    return __builtin_memcpy(dst,src,n);
}
void *candidate_move(void *dst,const void *src,unsigned long n){
    return __builtin_memmove(dst,src,n);
}
void *candidate_set(void *dst,int c,unsigned long n){
    return __builtin_memset(dst,c,n);
}
int candidate_cmp(const void *a,const void *b,unsigned long n){
    return __builtin_memcmp(a,b,n);
}
void candidate_fixed(void *dst,const void *src){
    __builtin_memcpy_inline(dst,src,35);
    __builtin_memset_inline((char *)dst+35,0x182,23);
}
typedef int (*Value)(void);
typedef void *(*Buffer)(void);
typedef unsigned long (*Length)(void);
void *candidate_sequence(Buffer dst,Value value,Length n){
    return __builtin_memset(dst(),value(),n());
}

#if !__has_builtin(__builtin_strlen)
#error missing strlen builtin advertisement
#endif
_Static_assert(__builtin_strlen("he" "llo\0tail")==5,"strlen folds first zero");
_Static_assert(__builtin_strlen("")==0,"empty literal");
_Static_assert(_Generic(__builtin_strlen("x"),unsigned long:1,default:0),"size_t result");
unsigned long candidate_strlen(const char *s){return __builtin_strlen(s);}
unsigned long candidate_strlen_side(const char *(*source)(void)){return __builtin_strlen(source());}
