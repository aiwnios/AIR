/* The +1 is beyond host x87 precision, but affects which side of a
 * binary32/binary64 midpoint the integer lies on. Check static conversion
 * against the actual (volatile) runtime conversion and explicit hex values. */
#if __BITINT_MAXWIDTH__ >= 103
typedef unsigned _BitInt(102) U;
typedef _BitInt(103) S;
#define BASE ((U)1<<100)
#define FMID (BASE+((U)1<<76))
#define DMID (BASE+((U)1<<47))
static const float f[]={(float)(FMID-1),(float)FMID,(float)(FMID+1),
                        (float)-(S)(FMID+1)};
static const double d[]={(double)(DMID-1),(double)DMID,(double)(DMID+1),
                         (double)-(S)(DMID+1)};
static volatile U fr[]={FMID-1,FMID,FMID+1},dr[]={DMID-1,DMID,DMID+1};
static volatile S sf=-(S)(FMID+1),sd=-(S)(DMID+1);
int main(void){
    for(int i=0;i<3;i++)
        if(f[i]!=(float)fr[i]||d[i]!=(double)dr[i])return 1+i;
    if(f[0]!=0x1p100f||f[1]!=0x1p100f||f[2]!=0x1.000002p100f||
       f[3]!=-0x1.000002p100f||f[3]!=(float)sf)return 4;
    if(d[0]!=0x1p100||d[1]!=0x1p100||d[2]!=0x1.0000000000001p100||
       d[3]!=-0x1.0000000000001p100||d[3]!=(double)sd)return 5;
    return 0;
}
#else
int main(void){return 0;}
#endif
