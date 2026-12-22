typedef unsigned long W;
W plus3(W x,W a,W b){return x*a+b*x;}
W minus3(W x,W a,W b){return a*x-x*b;}
W weighted6(W x,W a,W b,W c,W d,W e){return x*a-b*x+c*x-x*d+e*x;}
unsigned narrow3(unsigned x,unsigned a,unsigned b){return x*a-b*x;}
unsigned char sum8(unsigned char x,unsigned char a,unsigned char b){return x*a+x*b;}
unsigned char diff8(unsigned char x,unsigned char a,unsigned char b){return x*a-x*b;}
W widened(unsigned x,unsigned a,unsigned b){return (W)(x*a)+(W)(x*b);}
W unrelated(W x,W a,W y,W b){return x*a-y*b;}
W shared(W x,W a,W b){W t=x*a;return (t-x*b)^(t+1);}
W literal(W x,W a){return x*a+x*9;}
W distinct_load(volatile W *x,W a,W b){return x[0]*a-x[0]*b;}
double floats(double x,double a,double b){return x*a+x*b;}
