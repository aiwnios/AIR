struct S { char x; int a[] __attribute__((aligned(64))); };
struct __attribute__((packed)) P { char x; int a; };
extern int x[]; extern struct Q q;
int a[__alignof__(x)==4?1:-1], b[__alignof__(((struct S*)0)->a)==64?1:-1], c[__alignof__(((struct P*)0)->a)==1?1:-1];
_Alignas(64) int aligned_object;
_Static_assert(__alignof(aligned_object)==64 && _Alignof(int)==4,"decl vs type");
int main(void) {
    struct S *p=0;
    return __alignof__((p++)->a)!=64 || p!=0;
}
