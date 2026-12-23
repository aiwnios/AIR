typedef __bf16 B;typedef _Float16 H;typedef __float128 Q;
B add_b(B a,B b){return a+b;} B sub_b(B a,B b){return a-b;} B mul_b(B a,B b){return a*b;} B div_b(B a,B b){return a/b;}
B neg_b(B a){return -a;} int cmp_b(B a,B b){return (a<b)|((a==b)<<1)|((a>b)<<2)|((a!=b)<<3);}
float b_to_f(B a){return a;} B f_to_b(float f){return f;} B q_to_b(Q q){return q;} Q b_to_q(B b){return b;}
H b_to_h(B b){return b;} B h_to_b(H h){return h;}
const B midpoint_b=1.0039062500000000000000000000000000000000000000000000000000001bf16;
const H midpoint_h=1.0004882812499999999999999999999999999999999999999999999999999F16;
const B negzero=-0.0bf16;const H subnormal=0x1p-24f16;
/* 2^126 + 2^118 is a bfloat halfway case near 2^126. */
const B high_int=(B)(((unsigned __int128)1<<126)+((unsigned __int128)1<<118)+1);
