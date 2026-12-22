#include "interface.h"

void consumer_run(int delta, Snapshot *out) {
    extern _Thread_local int fixture_tls;
    static _Thread_local int state = 501;
    int *mine = &fixture_tls;
    ++*mine;
    provider_update(delta,out);
    out->consumer_addr = mine;
    ++state;
    out->consumer_state = state;
}
