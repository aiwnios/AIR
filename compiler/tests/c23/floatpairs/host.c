#include "common.h"
fp2 host(fp2 x) { return (fp2){x[1]-1,x[0]+2}; }
int main(void) {
    fp2 x={1,2}, y={3,4};
    struct two t=mapped((struct two){1,2});if(t.a!=4 || t.b!=2)return 4;
    fp2 z=swap(x);
    if(z[0]!=2 || z[1]!=1) return 1;
    if(math_pair(x,0)!=1.25f || math_pair(x,1)!=2.5f) return 2;
    if(!compare_wide(x,y) || compare_wide(y,x)) return 3;
    y[0]=__builtin_nanf("");return compare_wide(x,y);
}
struct two native(struct two s) { return (struct two){s.a+1,s.b*2}; }
