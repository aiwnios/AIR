#include "interface.h"

thread_local int fixture_tls = 101;
static _Thread_local int zero;

int *provider_addr(void) { return &fixture_tls; }

void provider_update(int delta, Snapshot *out) {
    static _Thread_local int inner = 7;
    out->provider_addr = provider_addr();
    out->before = fixture_tls;
    fixture_tls += delta;
    out->after = fixture_tls;
    inner += 3;
    out->local_state = inner;
    zero += 2;
    out->zero_state = zero;
}
