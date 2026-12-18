extern int target(int);
extern int observes(int *);
extern int multi(int,int,int,int,int,int,int);
extern int __attribute__((ms_abi)) foreign(int);
extern int again(int) __attribute__((returns_twice));
int can_tail(int x) { return target(x); }
int local_escaped(int x) { return observes(&x); }
int stack_args(int x) { return multi(x,2,3,4,5,6,7); }
int adjust(int x) { return target(x) + 1; }
int different_abi(int x) { return foreign(x); }
int reenter(int x) { return again(x); }
