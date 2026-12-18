#if !__has_builtin(__builtin_has_attribute)
#error "the GNU declaration/type query must be available"
#endif

typedef int repro_fn(void) [[reproducible]];
typedef int plain_fn(void);
typedef int (*unseq_ptr)(void) [[unsequenced]];
plain_fn [[unsequenced]] typed;
int repro(void) [[reproducible]];
int unseq(void) [[unsequenced]];
int plain(void);
repro_fn *p;
unseq_ptr q;
int redeclared(void) [[reproducible]];
int redeclared(void);
int later(void);
int later(void) [[unsequenced]];

int legacy(void) __attribute__((__reproducible__));
[[gnu::unsequenced]] int vendor(void);
int ignored [[reproducible]](void);

static int ordinary;
static int placed __attribute__((section(".query_result")));
int hidden __attribute__((visibility("hidden")));
void opaque(void) __attribute__((noipa));

#define HAS(object, property) __builtin_has_attribute(object, property)
static_assert(HAS(repro_fn, reproducible));
static_assert(HAS(typed, unsequenced));
static_assert(!HAS(unseq_ptr, unsequenced));
static_assert(!HAS(p, reproducible));
static_assert(!HAS(&repro, reproducible));
static_assert(HAS(*p, __reproducible__));
static_assert(HAS(*q, unsequenced));
static_assert(!HAS(unseq, reproducible));
static_assert(!HAS(repro, unsequenced));
static_assert(HAS(redeclared, reproducible));
static_assert(HAS(later, unsequenced));
static_assert(HAS(legacy, reproducible));
static_assert(HAS(vendor, unsequenced));
static_assert(!HAS(ignored, reproducible));
static_assert(HAS(placed, section));
static_assert(HAS(placed, section(".query_" "result")));
static_assert(!HAS(placed, section(".elsewhere")));
static_assert(!HAS(ordinary, section));
static_assert(!HAS(typeof(placed), section));
static_assert(HAS(hidden, visibility("hidden")));
static_assert(!HAS(hidden, visibility("default")));
static_assert(HAS(opaque, __noipa__));
static_assert(HAS(opaque, noinline));
static_assert(__builtin_types_compatible_p(typeof(HAS(placed, section)), bool));

int main(void) {
    volatile int choose = 0;
    int n = 0;
    if (!HAS(*(choose++ ? repro : unseq), reproducible)) return 1;
    if (!HAS(*(choose++ ? unseq : repro), unsequenced)) return 2;
    if (!HAS(*(choose++ ? plain : repro), reproducible)) return 3;
    if (!HAS(*(choose++ ? p : q), reproducible)) return 4;
    if (!HAS(*(choose++ ? q : p), unsequenced)) return 5;
    if (HAS(*(choose++ ? plain : unseq), reproducible)) return 6;
    if (HAS(int[n++], reproducible)) return 7;
    return choose || n;
}
