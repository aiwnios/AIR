int s8(unsigned char x){int n=0;while(x){x&=x-1;++n;}return n;}
int s16(unsigned short x){int n=0;while(0!=x){n=n+1;x=x&(x-1);}return n;}
int s32(unsigned x){int n=0;while(x){x&=x-1;n+=1;}return n+(int)x;}
int s64(unsigned long long x){int n=0;while(x){x&=x-1;++n;}return n;}

int arbitrary(unsigned x,int n){while(x){x&=x-1;++n;}return n;}
unsigned unsigned_count(unsigned x){unsigned n=0;while(x){x&=x-1;++n;}return n;}
int signed_x(int x){int n=0;while(x){x&=x-1;++n;}return n;}
int volatile_x(volatile unsigned x){int n=0;while(x){x&=x-1;++n;}return n;}
int volatile_count(unsigned x){volatile int n=0;while(x){x&=x-1;++n;}return n;}
int atomic_count(unsigned x){_Atomic int n=0;while(x){x&=x-1;++n;}return n;}
int unsigned_narrower(unsigned x){int n=0;while(x){x&=(unsigned short)(x-1);++n;}return n;}
int extra(unsigned x){int n=0;while(x){n+=(int)(x&1)+1;x&=x-1;}return n;}
int early_exit(unsigned x){int n=0;while(x){x&=x-1;++n;if(n==3)break;}return n;}
int bottom(unsigned x){int n=0;do{x&=x-1;++n;}while(x);return n;}
int entered(unsigned x,int enter){
  int n=0;
  if(enter)goto inside;
  while(x){inside:x&=x-1;++n;}
  return n;
}
extern void touch(int *p);
int escaped(unsigned x){int n=0;touch(&n);while(x){x&=x-1;++n;}return n;}
