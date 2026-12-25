/* AIR_V128_FMA_ACCUM_MEM returns dst and computes every lane from the
 * pre-store inputs, including when dst overlaps either source. */
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#if LANE_BYTES == 4
typedef float Lane;
#define FUSED fused4
#define SPLIT split4
#define REF_FMA fmaf
#define EPSILON 0x1p-13f
#define MAX_LANE FLT_MAX
#elif LANE_BYTES == 8
typedef double Lane;
#define FUSED fused8
#define SPLIT split8
#define REF_FMA fma
#define EPSILON 0x1p-27
#define MAX_LANE DBL_MAX
#else
#error unsupported lane width
#endif

enum { N = 16 / sizeof(Lane) };
typedef void *Op(Lane *, const Lane *, const Lane *);
extern Op SPLIT;
#ifdef HAS_FUSED
extern Op FUSED;
#endif

static int check(Op *op, int fused) {
  /* The first triple gives different answers for fused and split rounding. */
  static const Lane triples[][3] = {
    {-1,1+EPSILON,1-EPSILON}, {1,1,(Lane)0x1p-24}, {-0.0,-0.0,1},
    {0,MAX_LANE,2}, {1,INFINITY,0}, {2,NAN,1}, {3,-7,11}, {13,-4,9}
  };
  /* dst, lhs, rhs offsets in lanes, including partial overlap both ways. */
  static const unsigned offsets[][3] = {{0,N,2*N},{1,0,2*N},{N,0,N+1},{1,1,1}};
  static const int rounds[] = {FE_TONEAREST,FE_DOWNWARD,FE_UPWARD,FE_TOWARDZERO};
  const unsigned cases=sizeof triples / sizeof *triples;
  for (unsigned r=0; r<sizeof rounds / sizeof *rounds; r++) {
    if (fesetround(rounds[r])) return 1;
    for (unsigned t=0; t<cases; t++) {
      for (unsigned a=0; a<sizeof offsets / sizeof *offsets; a++) {
        Lane data[3*N], before[3*N], want[N];
        for (unsigned j=0; j<N; j++) {
          const Lane *p=triples[(t+j)%cases];
          data[j]=p[0]; data[N+j]=p[1]; data[2*N+j]=p[2];
        }
        memcpy(before,data,sizeof data);
        unsigned d=offsets[a][0], l=offsets[a][1], h=offsets[a][2];
        feclearexcept(FE_ALL_EXCEPT);
        for (unsigned j=0; j<N; j++) {
          if (fused) {
            want[j]=REF_FMA(before[l+j],before[h+j],before[d+j]);
          } else {
            volatile Lane product=before[l+j]*before[h+j];
            want[j]=product+before[d+j];
          }
        }
        int flags=fetestexcept(FE_ALL_EXCEPT);
        feclearexcept(FE_ALL_EXCEPT);
        if (op(data+d,data+l,data+h)!=data+d) return 2;
        if (fetestexcept(FE_ALL_EXCEPT)!=flags) return 3;
        for (unsigned j=0; j<3*N; j++) {
          if (j<d || j>=d+N) {
            if (memcmp(&data[j],&before[j],sizeof(Lane))) return 4;
          } else if (memcmp(&data[j],&want[j-d],sizeof(Lane)) &&
                     !(isnan(data[j]) && isnan(want[j-d]))) {
            return 5;
          }
        }
      }
    }
  }
  return 0;
}

int main(void) {
  int rc=check(SPLIT,0);
#ifdef HAS_FUSED
  if (!rc) rc=check(FUSED,1);
#endif
  if (rc) fprintf(stderr,"packed %d-byte lanes: oracle failed (%d)\n",LANE_BYTES,rc);
  return rc;
}
