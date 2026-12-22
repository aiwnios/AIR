void f(void) __attribute__((aligned(256)));
void g(void) __attribute__((aligned(32)));
void f(void) {}
void g(void) {}
_Static_assert(__alignof__(f) == 256, "definition preserves declaration alignment");
_Static_assert(__alignof((g)) == 32, "same signature, different declaration");
_Static_assert(__alignof__(&f) == _Alignof(void (*)(void)), "pointer alignment");
int main(void) { f(); g(); return 0; }
