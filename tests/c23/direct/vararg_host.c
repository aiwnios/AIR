extern long add_variadic(long n,...);
extern long stack_named(long,long,long,long,long,long,long,double,double,double,double,double,double,double,double,double,...);
int main(void){
 return add_variadic(10,1L,2L,2.5,3L,3.75,4L,5.,5L,6.25,6L,7.5,7L,8.75,8L,10.,9L,11.25,10L,12.5)!=55 ||
        stack_named(1,2,3,4,5,6,7,1.,2.,3.,4.,5.,6.,7.,8.,9.,99L,101.)!=273;
}
