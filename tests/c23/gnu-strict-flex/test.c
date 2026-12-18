struct S0 { int x; char a[0]; };
struct S1 { int x; char a[1]; };
struct SN { int x; char a[8]; };
struct SX { int x; char a[]; };
struct Pad { long n; char c; char a[]; };
#define B(x,i) __builtin_object_size(x,i)
_Static_assert(sizeof(((struct S0*)0)->a)==0,"fixed 0");
_Static_assert(sizeof(((struct S1*)0)->a)==1,"fixed 1");
_Static_assert(sizeof(((struct SN*)0)->a)==8,"fixed 8");
int check(struct S0 *s0,struct S1 *s1,struct SN *sn,struct SX *sx) {
    return B(s0->a,0)!=~0UL || B(s0->a,1)!=0 || B(s0->a,2)!=0 || B(s0->a,3)!=0 ||
           B(s1->a,0)!=~0UL || B(s1->a,1)!=1 || B(s1->a,2)!=0 || B(s1->a,3)!=1 ||
           B(sn->a,0)!=~0UL || B(sn->a,1)!=8 || B(sn->a,2)!=0 || B(sn->a,3)!=8 ||
           B(sx->a,0)!=~0UL || B(sx->a,1)!=~0UL || B(sx->a,2)!=0 || B(sx->a,3)!=0;
}
int pad(void) { struct Pad p; return B(p.a,0)!=7 || B(p.a,1)!=7; }
