static const int qualified=7;
struct incomplete;
static int function(void) { return 1; }
static int calls;
static int never(void) { ++calls; return 0; }

_Static_assert(_Generic(const int, int:0, const int:1));
_Static_assert(_Generic(typeof(qualified), const int:1, int:0));
_Static_assert(_Generic(void, void:1, default:0));
_Static_assert(_Generic(struct incomplete, struct incomplete:1, default:0));
_Static_assert(_Generic(int(void), int (*)(void):0, int(void):1));
_Static_assert(_Generic(int[2], int *:0, int[2]:1));
_Static_assert(_Generic(qualified, const int:0, int:1));
_Static_assert(_Generic(function, int (*)(void):1, int(void):0));
_Static_assert(_Generic((void)0, void:1, default:0));

int main(void) {
    int a[2]={1,2};
    return !_Generic(a,int *:1,int[2]:0) ||
           _Generic(never(), int:0, default:1) ||
           _Generic(int,int:0, default:never()) || calls;
}
