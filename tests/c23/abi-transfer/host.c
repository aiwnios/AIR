#include "types.h"
#include <stdio.h>
#include <string.h>
II get_i(U a,U b){return (II){a^0x9123u,b+17u};}
ID get_id(double a,U b){return (ID){b^381u,-a};}
DI get_di(U a,double b){return (DI){b*0.5,a+41u};}
DD get_d(double a,double b){return (DD){b+1.25,a-3.5};}
II consume(II v){return get_i(v.y,v.x);}
ID consume_id(ID v){return get_id(v.y,v.x);}
DD consume_dd(DD v){return get_d(v.y,v.x);}
W wide(W a,W b){return (a<<11)^(a>>23)^b*7;}
void touch(II*p){p->x^=p->y;p->y+=19;}
U observation(II v){return v.x*3+v.y;}
static U state=0x9e3779b97f4a7c15ul;
static U next(void){state^=state<<13;state^=state>>7;return state^=state<<17;}
/* No padding: each tested class is one full eightbyte. */
#define CHECK(T,actual,expected) do{T g=(actual),w=(expected);if(memcmp(&g,&w,sizeof g)){fprintf(stderr,"%s %u\n",#actual,i);return 1;}}while(0)
int main(void){
 for(unsigned i=0;i<8192;i++){
  U a=next(),b=next(),c=next(),d=next(); double x=(double)(long)(a>>12)*0.25,y=(double)(long)(b>>12)*0.5;
  W p=(W)a<<64|b,q=(W)c<<64|d,v=p+q;
  II h={a,b},j={c,d}; ID id={a,x}; DD dd={x,y}; III s={a,b,c},se={a,b,c^d};
  CHECK(II,direct(a,b),get_i(a,b));CHECK(II,swapped(a,b),get_i(b,a));
  CHECK(ID,mixed(y,a),get_id(y,a));CHECK(DI,mixtwo(a,y),get_di(a,y));CHECK(DD,doubles(x,y),get_d(x,y));
  CHECK(II,pass_pair(h),consume(h));CHECK(DD,pass_double(dd),consume_dd(dd));CHECK(ID,pass_mix(id),consume_id(id));
  CHECK(W,pass_wide(p,q),wide(p,q));CHECK(W,cross(p,q),wide(q,p));CHECK(W,sumw(p,q),p+q);
  CHECK(II,branch_p(i&1,h),((i&1)?get_i(a+2,b):consume(h)));
  CHECK(II,duplicate(a),get_i(a,a));CHECK(II,indirect(get_i,a,b),get_i(b,a));
  CHECK(W,pressure(p,q,v,a,d),wide(q,p)+(wide(v,q)^v)+p*a+d);
  II pa=h;((unsigned char*)&pa)[0]=(unsigned char)c;CHECK(II,partial(h,c),consume(pa));
  II ex=h;touch(&ex);CHECK(II,escape(h),ex);CHECK(II,vol(h),get_i(a,b));CHECK(II,twice(h,j),get_i(observation(h),d));
  CHECK(III,hidden(s,d),se);
 }
 puts("163840 mixed SysV ABI results passed");return 0;
}
