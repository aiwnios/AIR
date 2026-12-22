static int n;
static int records[16];
static void record(int *x){records[n++]=*x;}

static int process(void){
  int total=0;
outer:
  for(int i=0;i<5;i++){
    int outer_cookie __attribute__((cleanup(record)))=i+4;
    for(int j=0;j<3;j++){
      int inner_cookie __attribute__((cleanup(record)))=j+10;
      if(i==2)break outer;
      if(j==1)continue outer;
      total+=1;
    }
  }
  named_switch: switch(total){
    case 2:
      for(;;)break named_switch;
      return -100;
    default:return -200;
  }
  int j=0;
  named_do: do {
    ++j;
    while(j<2)continue named_do;
  }while(j<2);
  return total+j;
}
int main(void){
  int expected[]={10,11,4,10,11,5,10,6};
  if(process()!=4||n!=8)return 1;
  for(int i=0;i<8;i++)if(records[i]!=expected[i])return 2;
  return 0;
}

#ifdef INVALID
void invalid(void){
  not_loop: { while(1) break not_loop; }
  first: nearest: while(1){ break first; break nearest; }
  named_switch: switch(1) { case 1: continue named_switch; }
  not_active: while (({break not_active; 1;})) {}
}
#endif
