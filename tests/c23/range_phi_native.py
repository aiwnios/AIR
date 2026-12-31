#!/usr/bin/env python3
"""Native range-combine regression for reordered switch-join phi inputs."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

cc, host = sys.argv[1:3]
source = r"""
long f1(char fc,long decpt,int precision,int dot,int alt,long len){
 int use_exp=0;
 switch(fc){
 case 'e':use_exp=1;break;
 case 'f':break;
 case 'g':if(decpt<=-4||decpt>(dot?precision-1:precision))use_exp=1;break;
 case 'r':if(decpt<=-4||decpt>16)use_exp=1;break;
 default:return -1;
 }
 return use_exp;
}
long f2(char fc,long decpt,int precision,int dot,int alt,long len){
 int use_exp=0;
 switch(fc){
 case 'e':use_exp=1;len=precision;break;
 case 'f':len=decpt+precision;break;
 case 'g':if(decpt<=-4||decpt>(dot?precision-1:precision))use_exp=1;
   if(alt)len=precision;break;
 case 'r':if(decpt<=-4||decpt>16)use_exp=1;break;
 default:return -1;
 }
 return len*2+use_exp;
}
long f3(char fc,long decpt,int precision,int dot,int alt,long len){
 int exp=0,use_exp=0;
 long start,end=len;
 switch(fc){
 case 'e':use_exp=1;end=precision;break;
 case 'f':end=decpt+precision;break;
 case 'g':if(decpt<=-4||decpt>(dot?precision-1:precision))use_exp=1;
   if(alt)end=precision;break;
 case 'r':if(decpt<=-4||decpt>16)use_exp=1;break;
 default:return -1;
 }
 if(use_exp){exp=(int)decpt-1;decpt=1;}
 start=decpt<=0?decpt-1:0;
 if(!use_exp&&dot)end=end>decpt?end:decpt+1;
 else end=end>decpt?end:decpt;
 return decpt*10000000+start*10000+end*100+exp*2+use_exp;
}
long f4(char fc,long decpt,int precision,int dot,int alt,long len){
 int use_exp=0;
 switch(fc){
 case 'g':if(decpt<=-4||decpt>precision)use_exp=1;break;
 case 'r':if(decpt<=-4||decpt>16)use_exp=1;break;
 default:return -1;
 }
 return use_exp;
}
"""
oracle = r"""
#include <stdio.h>
typedef long F(char,long,int,int,int,long);
#define P(n) F f##n,ref_f##n;
P(1)P(2)P(3)P(4)
int main(void){
 F *a[]={f1,f2,f3,f4},*b[]={ref_f1,ref_f2,ref_f3,ref_f4};
 const char fc[]={'e','f','g','r','X'};
 for(int n=0;n<4;n++){
  unsigned cnt=0;
  for(int i=0;i<5;i++)for(long d=-330;d<=330;d++)for(int p=0;p<32;p++)for(int k=0;k<4;k++){
   long x=a[n](fc[i],d,p,k&1,k>>1,10),y=b[n](fc[i],d,p,k&1,k>>1,10);
   if(x!=y&&!cnt++)printf("f%d first: %c %ld %d %d: %ld != %ld\n",n+1,fc[i],d,p,k,x,y);
  }
  if(cnt) return 1;
 }
}
"""

with tempfile.TemporaryDirectory() as d:
    p = Path(d)
    src, ref, driver = p/"range.c", p/"ref.c", p/"driver.c"
    src.write_text(source)
    ref.write_text(source.replace(" f1(", " ref_f1(").replace(" f2(", " ref_f2(")
                         .replace(" f3(", " ref_f3(").replace(" f4(", " ref_f4("))
    driver.write_text(oracle)
    sp.run([host, "-O0", "-c", ref, "-o", p/"ref.o"], check=True)
    sp.run([host, "-O2", "-c", driver, "-o", p/"driver.o"], check=True)
    for flags in (["-O2"], ["-O3"], ["-O3", "-g"], ["-O3", "--no-air-cfg-cleanup"],
                  ["-O3", "--air-schedule=fast"]):
        sp.run([cc, *flags, "-fintegrated-as", "-c", src, "-o", p/"range.o"], check=True)
        sp.run([host, p/"range.o", p/"ref.o", p/"driver.o", "-o", p/"check"], check=True)
        sp.run([p/"check"], check=True)
print("1,692,160 GCC-checked results per tier; switch-join phi preservation passed")
