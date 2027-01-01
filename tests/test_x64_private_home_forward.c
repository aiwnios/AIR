#include "air/emitters/x86_64.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>
static void seed(X64Stream *s,X64RbpCache *c,unsigned reg,int private_home){
  *c=(X64RbpCache){.end=s->len,.disp=-64,.reg=(uint8_t)reg,.private_home=(uint8_t)private_home};
  s->private_home_cache=c;
}
int main(void){
 uint8_t bytes[128]; unsigned count=0;
 for(unsigned cached=0;cached<16;cached++)for(unsigned dst=0;dst<16;dst++)for(unsigned wide=0;wide<2;wide++){
   X64Stream s={.bytes=bytes,.cap=sizeof bytes};X64RbpCache c;
   seed(&s,&c,cached,1);x64_lea_disp_width(&s,dst,5,-80,wide);
   int keep=dst!=cached&&dst!=4&&dst!=5;
   assert(!s.failed&&(c.end==s.len)==keep&&c.extended==keep);
   x64_test_rr_width(&s,8,8,wide);assert((c.end==s.len)==keep);++count;
   seed(&s,&c,cached,1);x64_lea_sum_width(&s,dst,5,8,wide);assert((c.end==s.len)==keep);++count;
   seed(&s,&c,cached,1);x64_lea_scaled_disp_width(&s,dst,5,8,2,-32,wide);assert((c.end==s.len)==keep);++count;
   seed(&s,&c,cached,1);x64_lea_index_disp_width(&s,dst,8,1,7,wide);assert((c.end==s.len)==keep);++count;
   seed(&s,&c,cached,1);x64_cmp_rr_width(&s,0,15,wide);assert(c.end==s.len&&c.extended);++count;
   seed(&s,&c,cached,0);x64_test_rr_width(&s,0,0,wide);assert(c.end!=s.len&&!c.extended);++count;
   /* Unknown raw instruction, memory write (including overlap), control
    * transfer, and partial register write cannot resurrect the witness. */
   seed(&s,&c,cached,1);x64_store_mem(&s,5,-60,0,4);x64_test_rr(&s,8,8);assert(c.end!=s.len);++count;
   seed(&s,&c,cached,1);x64_zero_extend32(&s,cached);x64_test_rr(&s,0,0);assert(c.end!=s.len);++count;
   seed(&s,&c,cached,1);x64_jmp_rel32(&s);x64_test_rr(&s,0,0);assert(c.end!=s.len);++count;
   assert(!s.failed);
 }
 printf("%u explicit GPR effect and invalidation cases passed\n",count);
 return 0;
}
