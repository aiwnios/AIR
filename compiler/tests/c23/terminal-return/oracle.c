#include <limits.h>
#include <math.h>
#include <stdio.h>
extern int direct(int,int),with_alias(volatile int *,int *),with_float(double,double);
extern int shared_false(int,int),observed_arm(int,volatile int *),inverted(int,int);
extern int raw_integer(int),label_entry(int,int),targetable_asm(int,int),not_return_arms(int,int);
extern long wide_return(int,int);
extern int inverse_float(double,double),inverse_alias(volatile int *,int *);
extern int inverse_shared_false(int,int),inverse_observed_arm(int,int,volatile int *);
extern int inverse_raw(int);
int main(void){
  const int probe[]={INT_MIN,-55,-1,0,1,5,7,8,9,55,INT_MAX};
  for(unsigned i=0;i<sizeof probe/sizeof *probe;i++){
    int a=probe[i];
    for(unsigned j=0;j<sizeof probe/sizeof *probe;j++){
      int b=probe[j],cmp=a>=b;
      if(direct(a,b)!=cmp||inverted(a,b)!=!cmp||wide_return(a,b)!=cmp||
         raw_integer(a)!=!!a||shared_false(a,b)!=!!(a&&b>=8)||
         label_entry(a,b)!=!!(b==7||cmp)||targetable_asm(a,b)!=cmp||
         not_return_arms(a,b)!=(cmp?4:0))return 1;
      int seen=11;
      if(observed_arm(a,&seen)!=(a!=5)||seen!=(a!=5?14:11))return 2;
      seen=11;
      if(inverse_observed_arm(a,b,&seen)!=!cmp||seen!=11+cmp||
         inverse_shared_false(a,b)!=!(a&&b>=8)||inverse_raw(a)!=!a)return 6;
    }
  }
  for(int n=-100;n<=100;n++){
    int x=n,y=3*n;
    int want=x!=y+1;
    if(with_alias(&x,&y)!=want||x!=n+1||y!=3*n+1)return 3;
    if(with_alias(&x,&x)!=1||x!=n+3)return 4;
    x=n;y=3*n;
    if(inverse_alias(&x,&y)!=want||x!=n+1||y!=3*n+1)return 7;
    if(inverse_alias(&x,&x)!=1||x!=n+3)return 8;
  }
  const double fp[]={NAN,-INFINITY,-1.0,-0.0,0.0,1.0,INFINITY};
  for(unsigned i=0;i<sizeof fp/sizeof *fp;i++)
    for(unsigned j=0;j<sizeof fp/sizeof *fp;j++)
      if(with_float(fp[i],fp[j])!=(fp[i]==fp[j])||
         inverse_float(fp[i],fp[j])!=!(fp[i]<fp[j]))return 5;
  puts("terminal return oracle: integer widths, ordered effects, NaN and shared exits");
  return 0;
}
