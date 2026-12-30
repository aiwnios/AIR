#include <stdio.h>
#include <stdint.h>
struct S { unsigned a:9,b:10,c:10; };
struct __attribute__((packed)) P { unsigned a:9,b:10,c:10; };
struct __attribute__((packed)) U { char ch; struct S s; };
struct C { struct S s[2]; };
struct D { volatile struct S s[2]; };
struct Z { unsigned a:8; signed b:8; unsigned c:8; };
static struct S s={511,1023,333}; static int calls;
__attribute__((noinline)) struct S *get(void){++calls;return &s;}
__attribute__((noinline)) unsigned rhs(void){++calls;return 501;}
__attribute__((noinline)) unsigned ordinary(struct S *p,unsigned v){return p->b=v;}
__attribute__((noinline)) unsigned vol(volatile struct S *p,unsigned v){return p->b=v;}
__attribute__((noinline)) unsigned packed(struct P *p,unsigned v){return p->b=v;}
__attribute__((noinline)) unsigned unaligned(struct U *p,unsigned v){return p->s.b=v;}
__attribute__((noinline)) unsigned vol_index(volatile struct S *p,unsigned v){return p[1].b=v;}
__attribute__((noinline)) unsigned vol_nested(volatile struct C *p,unsigned v){return p->s[1].b=v;}
__attribute__((noinline)) unsigned vol_member(struct D *p,unsigned v){return p->s[1].b=v;}
__attribute__((noinline)) unsigned vol_arith(volatile struct C *p,unsigned v){return (p->s+1)->b=v;}
__attribute__((noinline)) unsigned vol_cond(volatile struct C *p,unsigned v,int k){return (k?p->s:p->s+1)->b=v;}
__attribute__((noinline)) unsigned vol_comma(volatile struct C *p,unsigned v){return (v++,p->s)->b=v;}
__attribute__((noinline)) unsigned nested(struct C *p,unsigned v){return p->s[1].b=v;}
__attribute__((noinline)) signed signed_byte(struct Z *p,signed v){return p->b=v;}
struct W { unsigned __int128 a:65, b:40,c:23; };
__attribute__((noinline)) unsigned __int128 wide(struct W *p,unsigned __int128 v){return p->b=v;}
int main(void){
  unsigned r=(get()->b=rhs()); if(calls!=2||r!=501||s.a!=511||s.b!=501||s.c!=333)return 1;
  struct Z z={231,-5,172};
  if(signed_byte(&z,-77)!=-77||z.a!=231||z.b!=-77||z.c!=172)return 4;
  struct P p={511,1023,333}; struct U u={7,{511,1023,333}};
  struct W w={((unsigned __int128)1<<65)-1,0,123};
  volatile struct S v={511,1023,333};
  if(ordinary(&s,311)!=311||packed(&p,312)!=312||unaligned(&u,313)!=313||vol(&v,314)!=314||wide(&w,0xdeadbeef01)!=0xdeadbeef01)return 2;
  if(s.a!=511||s.c!=333||p.a!=511||p.c!=333||u.ch!=7||u.s.a!=511||u.s.c!=333||v.a!=511||v.c!=333||w.a!=((unsigned __int128)1<<65)-1||w.b!=0xdeadbeef01||w.c!=123)return 3;
  puts("ok");return 0;
}
