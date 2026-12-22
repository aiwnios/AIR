extern int outside(int,...);
__attribute__((noinline)) static int local(int n,...) {
    __builtin_va_list ap;
    __builtin_va_start(ap,n);
    int x=__builtin_va_arg(ap,int);
    __builtin_va_end(ap);
    return n+x;
}
int public_edge(void){return outside(1,2);}
int private_edge(void){return local(outside(1,2),3);}
int indirect_edge(int (*fn)(int,...)){return fn(1,2);}
