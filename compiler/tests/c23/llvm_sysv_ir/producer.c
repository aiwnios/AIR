extern signed char native_s(signed char x);
extern unsigned short native_u(unsigned short x);
extern _Bool native_b(_Bool x);
extern unsigned char native_mixed(int a, signed char b, unsigned short c, _Bool d, unsigned long e, long f, signed char g, unsigned short h);
signed char narrow_s(signed char x){return native_s(x);}
unsigned short narrow_u(unsigned short x){return native_u(x);}
_Bool narrow_b(_Bool x){return native_b(x);}
unsigned char mixed(int a, signed char b, unsigned short c, _Bool d, unsigned long e, long f, signed char g, unsigned short h){
    return native_mixed(a,b,c,d,e,f,g,h)+1U;
}
unsigned compute(unsigned seed,unsigned count,volatile unsigned *p) {
  unsigned ans=seed;
  for(unsigned i=0;i<count;i++){
    unsigned k=i&7;
    switch(k) {
      case 0: ans+=0x80000000U;break;
      case 1: ans*=7U;break;
      case 3: ans=ans >> 4;break;
      case 5: ans=ans << 3;break;
      case 6: ans ^= p[1];break;
      case 7: --ans;break;
      default:ans^=i;break;
    }
    *p=ans;
  }
  return ans + *p;
}
int ptrtest(const unsigned char *p, const unsigned char *end) { return p+2 < end; }
_Bool bmem(volatile _Bool *p, int x) { *p = x; return *p; }
signed char callback(signed char (*p)(signed char, unsigned short, _Bool), signed char a, unsigned short b, _Bool c){
    return p(a,b,c);
}

typedef signed char (*AddressOnly)(signed char,unsigned short,_Bool);
extern signed char native_address_only(signed char,unsigned short,_Bool);
AddressOnly external_function_address(void){return native_address_only;}
AddressOnly external_relocated_pointer=native_address_only;
