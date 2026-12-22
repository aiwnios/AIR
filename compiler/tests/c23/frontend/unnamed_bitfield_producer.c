#include "unnamed_bitfield_abi.h"
struct Transfer pass(struct Transfer item) {
    item.header += 8;
    item.body.payload += 11;
    item.marker += 4;
    return item;
}

struct BigAligned big_aligned_round_trip(struct BigAligned arg) {
    arg.first += 2;
    arg.last += 3;
    arg.bits = !arg.bits;
    return arg;
}
struct SmallAligned small_aligned_round_trip(struct SmallAligned arg) {
    arg.first += 4;
    arg.last += 5;
    arg.bits = !arg.bits;
    return arg;
}
