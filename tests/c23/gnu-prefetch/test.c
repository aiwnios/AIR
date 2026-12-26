#if defined(__has_builtin) && !__has_builtin(__builtin_prefetch)
#error prefetch builtin capability must be advertised
#endif
static char target;
static unsigned evaluations;
static char *address(void){ ++evaluations; return &target; }
int main(void) {
    __builtin_prefetch(address());
    __builtin_prefetch(address(),0,0);
    __builtin_prefetch(address(),0,1);
    __builtin_prefetch(address(),0,2);
    __builtin_prefetch(address(),1,0);
    __builtin_prefetch(address(),1,1);
    __builtin_prefetch(address(),1,2);
    __builtin_prefetch(address(),1,3);
    /* The hint is not an architectural load, even at an invalid address.
       Evaluation of its operand, however, must still occur exactly once. */
    __builtin_prefetch((++evaluations,(void*)0));
    __builtin_prefetch((void*)1,0,3);
    target=3;
    __builtin_prefetch(&target,0,3);
    unsigned copy=target;
    target=5;
    __builtin_prefetch(&target,1,3);
    return evaluations!=9||copy!=3||target!=5;
}
