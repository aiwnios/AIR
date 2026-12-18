#define YES
#if 0
#error bad first branch
#elifdef YES
#define A 12
#endif
#if 0
#error bad first branch
#elifndef NO
#define B 20
#endif
int main(void) { return A + B != 32; }
