extern int missing(void);
volatile int left_reads;
static int f(void) {
    return 17;
    asm volatile (".pushsection .air_local_metadata,\"a\"\n"
                  ".globl guard_marker\nguard_marker:\n.byte 91\n.popsection" : : : "memory");
    if((++left_reads,0) && missing()) ++left_reads;
    if((++left_reads,1) || missing()) ++left_reads;
    return 0;
}
int main(void) {
    int a=(++left_reads,0) && missing();
    int b=(++left_reads,1) || missing();
    return !(f()==17 && a==0 && b==1 && left_reads==2);
}
