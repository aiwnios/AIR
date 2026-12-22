#include <stdatomic.h>
int main(void) {
    _Atomic int v = 5;
    int expected = 5;
    if (!atomic_compare_exchange_strong(&v,&expected,11)) return 1;
    return atomic_fetch_add(&v,4) != 11 || atomic_load(&v) != 15;
}
