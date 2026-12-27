/* An unaligned 128-bit carrier may have a seventeenth storage byte. The
   assignment result is the converted field value, not either storage word. */
typedef signed __int128 I;
typedef unsigned __int128 U;
#define FIELDS(X) X(1,128) X(2,127) X(3,126) X(4,125) X(5,124) X(6,123) X(7,122) \
                  X(3,127) X(7,128) X(3,125) /* last ends exactly at 128 */
#define CHECK_FN(ID,T,OFF,W) \
  struct __attribute__((packed)) ID { unsigned lo:OFF; T value:W; unsigned hi:(136-OFF-W); }; \
  static __attribute__((noinline)) int check_##ID(T input,T expected,unsigned salt){ \
    volatile struct ID field={0}; \
    unsigned lo=(salt*29+1)&((1u<<OFF)-1),hi=(salt*13+2)&((1u<<(136-OFF-W))-1); \
    field.lo=lo;field.hi=hi; \
    T assigned=(field.value=input); \
    return assigned==expected&&field.value==expected&&field.lo==lo&&field.hi==hi; \
  }
#define BOTH(OFF,W) CHECK_FN(s##OFF##_##W,I,OFF,W) CHECK_FN(u##OFF##_##W,U,OFF,W)
FIELDS(BOTH)
int main(void){
#define RUN(OFF,W) { \
  U edge=(U)1<<(W-2),mask=~(U)0>>(128-W); \
  I neg=-(I)edge+37,pos=(I)(edge-19); \
  if(!check_s##OFF##_##W(neg,neg,0)||!check_s##OFF##_##W(pos,pos,1)|| \
     !check_u##OFF##_##W(~(U)0,mask,2)||!check_u##OFF##_##W(edge+53,edge+53,3))return 1; \
}
  FIELDS(RUN)
  return 0;
}
