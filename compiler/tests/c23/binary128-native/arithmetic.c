typedef __float128 Q;
Q precise(void){ return 0x1.0000000000000000000000000001p0Q; }
const Q global=0x1.0000000000000000000000000001p0Q;
Q plus(Q a,Q b){return a+b;} Q minus(Q a,Q b){return a-b;}
Q mul(Q a,Q b){return a*b;} Q divi(Q a,Q b){return a/b;} Q negate(Q a){return -a;}
int cmp(Q a,Q b){return ((a==b)<<5)|((a!=b)<<4)|((a<b)<<3)|((a<=b)<<2)|((a>b)<<1)|(a>=b);}
Q widenlong(long double x){return x;} long double bar(Q x){return x;}
Q widenf(float x){return x;} float narrowf(Q q){return q;}
Q widenu(unsigned long x){return x;} unsigned long narrowu(Q x){return x;}
Q sump(Q a,Q b,Q c,Q d,Q e,Q f,Q g,Q h,Q i){return a+b+c+d+e+f+g+h+i;}
struct Box{Q x;}; struct Box bx(struct Box x){x.x+=1.0Q;return x;}
int truth(Q x){return x?1:0;}
