#include "fixture.h"
struct packet produce(enum byte_u u, enum byte_s s,enum half_u h,enum half_s n) {
    return (struct packet){u,s,h,n};
}
