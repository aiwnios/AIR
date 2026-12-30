#include "types.h"
II direct(unsigned long x,unsigned long y){return get_i(x,y);}
II swapped(unsigned long x,unsigned long y){return get_i(y,x);}
ID mixed(double y,unsigned long x){return get_id(y,x);}
DI mixtwo(unsigned long x,double y){return get_di(x,y);}
DD doubles(double x,double y){return get_d(x,y);}
II pass_pair(II x){return consume(x);}
DD pass_double(DD x){return consume_dd(x);}
ID pass_mix(ID x){return consume_id(x);}
W pass_wide(W a,W b){return wide(a,b);}
W cross(W a,W b){return wide(b,a);}
II branch_p(int k,II a){if(k)return get_i(a.x+2,a.y);return consume(a);}
W sumw(W a,W b){return a+b;}
II duplicate(U a){return get_i(a,a);}
II indirect(II(*fn)(U,U),U a,U b){return fn(b,a);}
W pressure(W a,W b,W c,U d,U e){
  W k=wide(b,a); W j=wide(c,b); return k+(j^c)+a*d+e;
}
II partial(II a,U n){((unsigned char*)&a)[0]=(unsigned char)n;return consume(a);}
II escape(II a){touch(&a);return a;}
II vol(II a){volatile U *p=&a.x,*q=&a.y;return get_i(*p,*q);}
II twice(II a,II b){U before=observation(a);a=b; return get_i(before,a.y);}
III hidden(III a,U v){a.z^=v;return a;}
