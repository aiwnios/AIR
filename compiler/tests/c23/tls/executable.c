#include "interface.h"
int main(void) {
    Snapshot s;
    if (provider_addr() != &fixture_tls || fixture_tls != 101) return 1;
    consumer_run(40,&s);
    if (s.provider_addr != &fixture_tls || s.consumer_addr != &fixture_tls ||
        s.before != 102 || s.after != 142 || s.local_state != 10 ||
        s.zero_state != 2 || s.consumer_state != 502) return 2;
    return fixture_tls != 142;
}
