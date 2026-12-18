static char target;
static unsigned evaluations;
static char *address(void){ ++evaluations; return &target; }
int main(void) {
    __builtin_prefetch(address());
    __builtin_prefetch(address(),0,0);
    __builtin_prefetch(address(),1,1);
    __builtin_prefetch(address(),1,2);
    return evaluations!=4;
}
