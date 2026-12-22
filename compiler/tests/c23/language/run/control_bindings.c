/* Each path changes state: this also catches fallthrough and goto lowering
 * that accidentally drops a live statement or reruns a declaration. */
int call(int, int);
int call(int a,int b) { return a*10+b; }
int global[];
int global[]={2,3,5};
static int increment(void) { static int n=6; return ++n; }
static int fold(int limit) {
    typedef int index_type;
    int score=0, step=1;
    for (index_type i=0;i<limit;++i) {
        switch (i) {
        case 0: score+=global[i]; break;
        case 1: continue;
        case 2: score+=3;
        default: score+=5; break;
        }
        ++step;
    }
    do { score--; } while (--step);
    while (score<20) score+=2;
    goto finish;
    score=0;
finish: int saved=score;
    return saved;
}
int main(void) {
    int a=increment(),b=increment();
    return !(call(a,b)==78 && fold(4)==21);
}
