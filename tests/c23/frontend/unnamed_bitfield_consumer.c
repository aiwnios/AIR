#include "unnamed_bitfield_abi.h"
#include <stddef.h>

union HoleUnion { char payload; int :20; };
struct Before { int :20; char payload; short member; };
struct Crossing { char payload[3]; int :25; char after; };
struct Named { char payload; int bits :20; };
struct ZeroWidth { char payload; int :0; char after; };

_Static_assert(sizeof(struct Hole) == 4 && _Alignof(struct Hole) == 1, "unnamed struct field");
_Static_assert(sizeof(union HoleUnion) == 3 && _Alignof(union HoleUnion) == 1, "unnamed union field");
_Static_assert(sizeof(struct Before) == 6 && offsetof(struct Before, member) == 4, "ordinary member alignment");
_Static_assert(sizeof(struct Crossing) == 9 && offsetof(struct Crossing, after) == 8, "field allocation unit");
_Static_assert(_Alignof(struct Named) == 4, "named field raises alignment");
_Static_assert(sizeof(struct ZeroWidth) == 5 && offsetof(struct ZeroWidth, after) == 4, "zero-width field");
_Static_assert(sizeof(struct Transfer) == 6 && offsetof(struct Transfer, marker) == 5, "embedding");

struct AlignedHole { char first; int __attribute__((aligned(8))) :20; char last; };
struct AlignedZero { char first; int :0 __attribute__((aligned(16))); char last; };
struct __attribute__((packed)) AlignedPacked {
    char first;
    __attribute__((aligned(4))) unsigned int bits :1 __attribute__((aligned(8)));
    char last;
};
#pragma pack(push,1)
struct PackCap {
    short first;
    __attribute__((aligned(16))) unsigned int bits :4;
    char last;
};
struct PackZero { char first; int __attribute__((aligned(8))) :0; char last; };
#pragma pack(pop)

#define LAYOUT(T, S, A, O) _Static_assert( \
    sizeof(struct T)==S && _Alignof(struct T)==A && offsetof(struct T,last)==O, #T)
LAYOUT(BigAligned, 32, 16, 17);
LAYOUT(SmallAligned, 4, 4, 3);
LAYOUT(AlignedHole, 12, 1, 11);
LAYOUT(AlignedZero, 17, 1, 16);
LAYOUT(AlignedPacked, 16, 8, 9);
LAYOUT(PackCap, 4, 1, 3);
LAYOUT(PackZero, 9, 1, 8);

int main(void) {
    struct Transfer original = { 12, { 15 }, 18 };
    struct Transfer value = pass(original);
    struct BigAligned big = big_aligned_round_trip((struct BigAligned){ 10, 1, 21 });
    struct SmallAligned small = small_aligned_round_trip((struct SmallAligned){ 12, 0, 27 });
    return value.header != 20 || value.body.payload != 26 || value.marker != 22
        || big.first != 12 || big.bits != 0 || big.last != 24
        || small.first != 16 || small.bits != 1 || small.last != 32;
}
