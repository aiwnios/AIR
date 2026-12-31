/* First native UBSan runtime: integer arithmetic diagnostics. This archive is
   linked only when undefined checking is requested; the runtime itself is
   uninstrumented. Wide host arithmetic makes every check defined. */
#include "sanitize_contract.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static __int128 val(uint64_t x,unsigned bits,int u){
  unsigned __int128 limit=(unsigned __int128)1<<bits;
  unsigned __int128 v=(unsigned __int128)x&(limit-1);
  return !u&&(v&(limit>>1))?(__int128)v-(__int128)limit:(__int128)v;
}
static void stop_if_requested(uint64_t flags){
  const char *options=getenv("UBSAN_OPTIONS");
  if(!(flags&AIR_UB_RECOVER)||(options&&strstr(options,"halt_on_error=1")))abort();
}
void __air_ubsan_check(uint64_t op,uint64_t bits,uint64_t flags,uint64_t a,uint64_t b,
                       const char *file,uint64_t line,uint64_t col){
  if(op==AIR_UB_UNREACHABLE){fprintf(stderr,"%s:%llu:%llu: runtime error: execution reached an unreachable program point\n",file?file:"<unknown>",(unsigned long long)line,(unsigned long long)col);abort();}
  if(op==AIR_UB_NULL){
    if(!a){fprintf(stderr,"%s:%llu:%llu: runtime error: null pointer access\n",file?file:"<unknown>",(unsigned long long)line,(unsigned long long)col);stop_if_requested(flags);}
    return;
  }
  if(op==AIR_UB_ALIGN){
    if(a&&b>1&&(a&(b-1))){fprintf(stderr,"%s:%llu:%llu: runtime error: misaligned address, requires %llu-byte alignment\n",file?file:"<unknown>",(unsigned long long)line,(unsigned long long)col,(unsigned long long)b);stop_if_requested(flags);}
    return;
  }
  if(op==AIR_UB_BOOL){if(a>1){fprintf(stderr,"%s:%llu:%llu: runtime error: invalid _Bool representation\n",file?file:"<unknown>",(unsigned long long)line,(unsigned long long)col);stop_if_requested(flags);}return;}
  if(op==AIR_UB_SIZE_MUL){if(b&&a>UINT64_MAX/b){fprintf(stderr,"%s:%llu:%llu: runtime error: variable array size overflow\n",file?file:"<unknown>",(unsigned long long)line,(unsigned long long)col);stop_if_requested(flags);}return;}
  if(!bits||bits>64)return;
  if(op==AIR_UB_VLA_BOUND){if(val(a,(unsigned)bits,(flags&AIR_UB_UNSIGNED)!=0)<=0){fprintf(stderr,"%s:%llu:%llu: runtime error: non-positive variable array bound\n",file?file:"<unknown>",(unsigned long long)line,(unsigned long long)col);stop_if_requested(flags);}return;}
  if(op==AIR_UB_BOUNDS){
    __int128 index=val(a,(unsigned)bits,(flags&AIR_UB_UNSIGNED)!=0);
    if(index<0||index>=(__int128)b){fprintf(stderr,"%s:%llu:%llu: runtime error: array index out of bounds (extent %llu)\n",file?file:"<unknown>",(unsigned long long)line,(unsigned long long)col,(unsigned long long)b);stop_if_requested(flags);}
    return;
  }
  int u=(flags&AIR_UB_UNSIGNED)!=0;
  if(u&&op<=AIR_UB_NEG)return;
  __int128 x=val(a,(unsigned)bits,u), y=val(b,(unsigned)bits,u);
  __int128 lo=-((__int128)1<<(bits-1)),hi=-lo-1,r=0;
  const char *message=NULL;
  switch(op){
  case AIR_UB_ADD:r=x+y;break;
  case AIR_UB_SUB:r=x-y;break;
  case AIR_UB_MUL:r=x*y;break;
  case AIR_UB_NEG:r=-x;break;
  case AIR_UB_DIV:
    if(y==0)message="division by zero";
    else if(!u&&x==lo&&y==-1)message="signed division overflow";
    break;
  case AIR_UB_SHL:case AIR_UB_SHR:{
    unsigned rb=(unsigned)(flags>>8);if(!rb||rb>64)rb=(unsigned)bits;
    y=val(b,rb,(flags&AIR_UB_RIGHT_UNSIGNED)!=0);
    if(y<0||y>=(__int128)bits)message="shift exponent out of range";
    else if(op==AIR_UB_SHL&&!u&&!(flags&AIR_UB_WRAP)){
      if(x<0)message="left shift of negative value";
      else if(x>(hi>>(unsigned)y))message="signed left shift overflow";
    }
    break;
  }
  default:return;
  }
  if(!message&&op<=AIR_UB_NEG&&!u&&(r<lo||r>hi))message="signed integer overflow";
  if(message){fprintf(stderr,"%s:%llu:%llu: runtime error: %s (%llu-bit integer)\n",file?file:"<unknown>",(unsigned long long)line,(unsigned long long)col,message,(unsigned long long)bits);stop_if_requested(flags);}
}

uint64_t __air_sanitize_stack_size(uint64_t bytes,uint64_t overhead){
  if(bytes>UINT64_MAX-overhead){fprintf(stderr,"AddressSanitizer: dynamic stack allocation size overflow\n");abort();}
  return bytes+overhead;
}

void __air_ubsan_float_cast(double value,uint64_t bits,uint64_t flags,const char *file,uint64_t line,uint64_t col){
  if(!bits||bits>64)return;
  unsigned width=(unsigned)bits;int u=(flags&AIR_UB_UNSIGNED)!=0;
  long double upper=1;for(unsigned i=0;i<width-(u?0:1);++i)upper*=2;
  long double lower=u?-1:-upper-1,x=value;
  if(!(x>lower&&x<upper)){fprintf(stderr,"%s:%llu:%llu: runtime error: floating-point value outside integer conversion range\n",file?file:"<unknown>",(unsigned long long)line,(unsigned long long)col);stop_if_requested(flags);}
}
