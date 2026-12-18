#include <stdint.h>

alignas(16) auto global_auto_16 = 11;
_Alignas(32) auto global_alignas_32 = 22;
constexpr alignas(16) auto global_constexpr_16 = 33;
alignas(0) auto global_auto_0 = 44;
__attribute__((aligned(16))) __auto_type global_gnu_auto = 55;
auto global_post_auto __attribute__((aligned(16))) = 66;

typedef int __attribute__((aligned(16))) aligned16_t;
alignas(32) aligned16_t overaligned_from_typedef = 77;
alignas(16) int overaligned_int = 88;

struct MemberAlign {
    char tag;
    aligned16_t td_member;
    int packed_member __attribute__((packed));
    int aligned_member[2] __attribute__((aligned(64)));
};

static_assert(alignof(global_auto_16) == 16);
static_assert(alignof(global_alignas_32) == 32);
static_assert(alignof(global_constexpr_16) == 16);
static_assert(alignof(typeof(global_constexpr_16)) == 4);
static_assert(alignof(global_auto_0) == alignof(int));
static_assert(__alignof__(global_gnu_auto) == 16);
static_assert(__alignof__(global_post_auto) == 16);
static_assert(alignof(typeof(overaligned_int)) == alignof(int));
static_assert(alignof(typeof_unqual(overaligned_int)) == alignof(int));
static_assert(alignof(typeof(overaligned_from_typedef)) == 16);
static_assert(__alignof__(typeof(((struct MemberAlign *)0)->td_member)) == 16);
static_assert(__alignof__(typeof(((struct MemberAlign *)0)->packed_member)) == alignof(int));
static_assert(__alignof__(typeof(((struct MemberAlign *)0)->aligned_member)) == alignof(int));

static int sum_outer(int arr[static const 3]) {
    return arr[0] + arr[1] + arr[2];
}

int main(void) {
    alignas(32) auto local_auto = 9;
    if (((uintptr_t)&global_auto_16 & 15u) != 0) return 1;
    if (((uintptr_t)&global_alignas_32 & 31u) != 0) return 2;
    if (((uintptr_t)&global_constexpr_16 & 15u) != 0) return 3;
    if (((uintptr_t)&global_gnu_auto & 15u) != 0) return 4;
    if (((uintptr_t)&global_post_auto & 15u) != 0) return 5;
    if (((uintptr_t)&local_auto & 31u) != 0) return 6;
    if (alignof(local_auto) != 32 || alignof(typeof(local_auto)) != 4) return 7;
    int vals[3] = {10, 20, 30};
    if (sum_outer(vals) != 60) return 8;
    if (global_auto_16 + global_alignas_32 + global_constexpr_16 +
        global_auto_0 + global_gnu_auto + global_post_auto +
        overaligned_from_typedef + overaligned_int + local_auto != 405) return 9;
    return 0;
}
