int global=103;int ext(int n){return n+2;}
extern int trial(int);extern double sq(double);
#include <stdio.h>
int main(){printf("%d %d %.3f\n",trial(5),trial(0),sq(1.25));return trial(5)!=17||trial(0)!=103||sq(1.25)!=1.5625;}
