typedef signed _BitInt(9) I9;
typedef unsigned _BitInt(17) U17;
typedef signed _BitInt(39) I39;
typedef unsigned _BitInt(1) U1;
static U17 array[3]={100,90000,130000};
volatile U17 mapped=90001;
static I9 f(I9 a, U1 b){return b ? a/11 : a%11;}
static I39 wide(I39 n){return (n>>9)+2;}
int main(void){
   U17 z=array[2]+10000;
   array[1]+=9;
   mapped+=17;
   if(z!=8928 || array[0]!=100 || array[1]!=90009 || mapped!=90018) return 1;
   if (f(-250,1)!=-22 || f(-250,0)!=-8) return 2;
   if (wide(-1234567890wb)!=(-1234567890LL>>9)+2) return 3;
   return 0;
}
