#include "common.h"
fp2 swap(fp2 x) { return __builtin_shufflevector(x,x,1,0); }
float math_pair(fp2 x,int i) {
    fp2 r=host(x)+(fp2){0.25f,-0.5f};
    return r[i];
}
int compare_wide(fp2 a,fp2 b) {
    fp4 v=__builtin_shufflevector(a,b,0,1,2,3);
    return v[0]==1 && v[1]==2 && v[2]==3 && v[3]==4;
}
struct two mapped(struct two s) {
    struct two x=native(s);return (struct two){x.b,x.a};
}
