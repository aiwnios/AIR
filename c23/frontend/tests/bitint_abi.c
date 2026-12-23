static_assert(sizeof(_BitInt(9))==2 && alignof(_BitInt(9))==2);
static_assert(sizeof(_BitInt(33))==8 && alignof(_BitInt(33))==8);
static_assert(sizeof(_BitInt(65))==16 && alignof(_BitInt(65))==8);
static_assert(sizeof(_BitInt(128))==16 && alignof(_BitInt(128))==8);
static_assert(alignof(__int128)==16);
struct PackedInt { char first; _BitInt(96) wide; char last; };
static_assert(sizeof(struct PackedInt)==32);
