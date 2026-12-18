static int signed_value(int k) {
    switch (k) {
    case -20 ... -10: return 1;
    case -3 ... 5: return 2;
    case 11: return 3;
    default: return 0;
    }
}
static int unsigned_value(unsigned k) {
    switch (k) {
    case 1 ... 4000000000U: return 4;
    case -2 ... -1: return 5;
    default: return 0;
    }
}
int main(void) {
    return signed_value(-21)!=0 || signed_value(-20)!=1 || signed_value(-10)!=1 ||
           signed_value(-9)!=0 || signed_value(0)!=2 || signed_value(5)!=2 ||
           signed_value(6)!=0 || signed_value(11)!=3 ||
           unsigned_value(4000000000U)!=4 || unsigned_value(4000000001U)!=0 ||
           unsigned_value(~0U)!=5 || unsigned_value(0)!=0;
}
