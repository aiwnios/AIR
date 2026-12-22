/* Reference decoder for the AArch64 logical-immediate N:immr:imms field.
 * Counts include noncanonical rotation aliases. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <air/risc64_bits.h>
#include <assert.h>
#include <stdio.h>

static uint64_t low_bits(unsigned n) {
  return n == 64 ? UINT64_MAX : (UINT64_C(1) << n) - 1;
}

static int decode(unsigned width,unsigned field,uint64_t *out,unsigned *element) {
  unsigned n = (field >> 12) & 1;
  unsigned r = (field >> 6) & 63;
  unsigned s = field & 63;
  unsigned length = 0, levels;
  for (unsigned tag=(n<<6)|((~s)&63); tag>1; tag>>=1) ++length;
  unsigned size = 1u << length;
  if (size < 2 || size > width) return 0;
  levels = size - 1;
  if ((s &= levels) == levels) return 0;
  r &= levels;
  uint64_t bits = low_bits(s+1);
  if (r) bits = ((bits >> r) | (bits << (size-r))) & low_bits(size);
  uint64_t value=0;
  for (unsigned i=0;i<width;i+=size) value|=bits<<i;
  *out=value;
  *element=size;
  return 1;
}

int main(void) {
  unsigned total[2]={0}, canonical[2]={0};
  uint32_t enc;
  assert(!arm_encode_bitmask_width(0,32,&enc));
  assert(!arm_encode_bitmask_width(UINT32_MAX,32,&enc));
  assert(!arm_encode_bitmask_width(UINT64_C(1)<<32,32,&enc));
  assert(!arm_encode_bitmask_width(0,64,&enc));
  assert(!arm_encode_bitmask_width(UINT64_MAX,64,&enc));
  assert(!arm_encode_bitmask_width(1,16,&enc));
  assert(arm_encode_bitmask_width(UINT32_C(0xfffffffe),32,&enc)&&enc==0x1f7800);
  for(unsigned test=0;test<2;++test) {
    unsigned width=test?64:32;
    for(unsigned field=0;field<8192;++field) {
      uint64_t value,got;
      unsigned size,got_size;
      if(!decode(width,field,&value,&size))continue;
      ++total[test];
      assert(arm_encode_bitmask_width(value,width,&enc));
      assert(!(enc&1023u));
      assert(decode(width,enc>>10,&got,&got_size)&&got==value&&got_size==size);
      /* A canonical field clears rotation bits which alias a smaller
       * element size. These fields are the 5,334 unique X table values. */
      unsigned rotation=(field>>6)&63;
      if(rotation<size) {
        ++canonical[test];
        assert(enc==(field<<10));
      } else {
        assert((enc>>10)==(field & ~((64u-size)<<6)));
      }
      if(width==64) {
        uint32_t via_air;
        assert(arm_encode_bitmask(value,&via_air)&&via_air==enc);
      }
    }
  }
  assert(total[0]==3648&&total[1]==7680);
  assert(canonical[0]==1302&&canonical[1]==5334);
  printf("32/64: %u/%u accepted fields, %u/%u canonical keys\n",
         total[0],total[1],canonical[0],canonical[1]);
}
