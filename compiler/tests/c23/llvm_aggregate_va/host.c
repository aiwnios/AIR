#include "fixture.h"
#include <stdio.h>

int main(void) {
    for (unsigned mode=ALL_REGS; mode<=ODD_OVERFLOW; ++mode) {
        const int outputs[] = {
            air_send(mode, 0),
            peer_send(mode, 0),
            air_send(mode, peer_collect),
            peer_send(mode, air_collect)
        };
        for (unsigned i=0; i<sizeof outputs/sizeof outputs[0]; ++i) {
            if (outputs[i] != 0) {
                fprintf(stderr, "mode=%u direction=%u validation line=%d\n", mode, i, outputs[i]);
                return 1;
            }
        }
    }
    return 0;
}
