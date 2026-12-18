#if !__has_builtin(__builtin_extract_return_addr)
#error missing builtin
#endif
static int count;
static unsigned char value;
__attribute__((noinline)) static unsigned char *once(void) { ++count; return &value; }
__attribute__((noinline)) static int real_pc(void) {
    void *raw=__builtin_return_address(0);
    return raw && __builtin_extract_return_addr(raw)==raw;
}
int main(void){
    _Static_assert(_Generic(__builtin_extract_return_addr(once()),void*:1,default:0),"void pointer result");
    return __builtin_extract_return_addr(once()) != (void *)&value || count!=1 ||
      __builtin_extract_return_addr((void*)0) || !real_pc();
}
