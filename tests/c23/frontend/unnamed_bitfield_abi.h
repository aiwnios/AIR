struct Hole { char payload; int :20; };
struct Transfer { char header; struct Hole body; char marker; };
struct Transfer pass(struct Transfer item);

struct BigAligned {
    char first;
    __attribute__((aligned(16))) unsigned int bits : 1;
    char last;
};
struct SmallAligned {
    char first;
    unsigned int bits : 1 __attribute__((aligned(2)));
    char last;
};
struct BigAligned big_aligned_round_trip(struct BigAligned arg);
struct SmallAligned small_aligned_round_trip(struct SmallAligned arg);
