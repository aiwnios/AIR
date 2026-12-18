extern int a;
const void *const p __attribute__((section(".testdata")))=&a;
const int n __attribute__((section(".testdata")))=3;
