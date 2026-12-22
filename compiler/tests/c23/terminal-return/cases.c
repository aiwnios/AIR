/* True/false arms must be literal and the truth is already a signed int. */
int direct(int a,int b){
  if(a>=b)return 1;
  return 0;
}
int with_alias(volatile int *seen,int *alias){
  int before=*seen;
  *seen=before+1;
  int after=++*alias;
  if(before!=after)return 1;
  return 0;
}
int with_float(double a,double b){
  if(a==b)return 1;
  return 0;
}
/* Short circuit: the earlier false edge can still reach return 0 directly. */
int shared_false(int enabled,int x){
  if(enabled&&x>=8)return 1;
  return 0;
}
/* Declines: evaluation, ordering, polarity and return ABI cannot be inferred. */
int observed_arm(int x,volatile int *p){
  if(x!=5){*p+=3;return 1;}
  return 0;
}
int inverted(int a,int b){if(a>=b)return 0;return 1;}
int inverse_float(double a,double b){if(a<b)return 0;return 1;}
int inverse_alias(volatile int *seen,int *alias){
  int before=*seen;
  *seen=before+1;
  int after=++*alias;
  if(before==after)return 0;
  return 1;
}
int inverse_shared_false(int enabled,int x){
  if(enabled&&x>=8)return 0;
  return 1;
}
int inverse_observed_arm(int a,int b,volatile int *p){
  if(a>=b){*p+=1;return 0;}
  return 1;
}
int inverse_raw(int x){if(x)return 0;return 1;}
int raw_integer(int x){if(x)return 1;return 0;}
long wide_return(int a,int b){if(a>=b)return 1;return 0;}
int label_entry(int a,int b){
  if(b==7)goto entered;
  if(a>=b){
entered: return 1;
  }
  return 0;
}
int targetable_asm(int a,int b){
  __asm__ __volatile__("":::"memory");
  if(a>=b)return 1;
  return 0;
}
int not_return_arms(int a,int b){
  int value;
  if(a>=b)value=4;
  else value=0;
  return value;
}
