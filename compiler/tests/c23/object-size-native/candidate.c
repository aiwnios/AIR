#if !__has_builtin(__builtin_object_size)
#error object-size feature query is missing
#endif

#define BOS __builtin_object_size
#define CHECK(n,x) do { if (!(x)) return n; } while (0)
#define ALL(n,p,a,b,c,d) CHECK(n, BOS(p,0)==(a) && BOS(p,1)==(b) && BOS(p,2)==(c) && BOS(p,3)==(d))
#define UNKNOWN (~0UL)
_Static_assert(_Generic(BOS((char *)0,0), unsigned long: 1, default: 0), "size_t result");

struct Part { int tag; char bytes[5]; char other[3]; };
struct Data { int head; struct Part part[3]; int end; };
static struct Data data;
static union { char bytes[5]; long word[2]; } overlay;
extern char external[16], incomplete[];
extern char *does_not_link(void);
extern volatile int must_not_load;
extern char *volatile must_not_load_ptr;

unsigned long unevaluated(int *k) {
    return BOS((does_not_link(), (char *)0), 0) ^
           BOS((must_not_load, (char *)0), 0) ^
           BOS(must_not_load_ptr++, 0) ^
           BOS(external + (*k)++, 0);
}

static int common(int choose, char *unknown) {
    char local[11], rows[4][6];
    volatile int spin=choose;
    unsigned cursor=0;
    ALL(1, local, 11,11,11,11);
    ALL(2, &local[3], 8,8,8,8);
    ALL(3, &local[11], 0,0,0,0);
    ALL(4, &data, 44,44,44,44);
    ALL(5, &data.part, 40,36,40,36);
    ALL(6, &data.part[1], 28,24,28,24);
    ALL(7, &data.part[1].tag, 28,4,28,4);
    ALL(8, &data.part[1].bytes[2], 22,3,22,3);
    ALL(9, data.part[1].other, 19,3,19,3);
    ALL(10, &rows[1], 18,18,18,18);
    ALL(11, &rows[1][2], 16,4,16,4);
    ALL(12, &overlay.bytes[2], 14,3,14,3);
    ALL(13, "abc", 4,4,4,4);
    ALL(14, &"abc"[2], 2,2,2,2);
    ALL(15, external, 16,16,16,16);
    ALL(16, incomplete, UNKNOWN,UNKNOWN,0,0);
    ALL(17, unknown, UNKNOWN,UNKNOWN,0,0);
    ALL(18, (void *)0, UNKNOWN,UNKNOWN,0,0);
    ALL(19, unknown++, UNKNOWN,UNKNOWN,0,0);
    ALL(20, local + cursor++, UNKNOWN,UNKNOWN,0,0);
    ALL(21, local + spin++, UNKNOWN,UNKNOWN,0,0);
    ALL(22, (0 && cursor++) ? unknown : &local[1], 10,10,10,10);
    CHECK(23, !cursor && spin==choose);
    CHECK(24, BOS(&local[1], 1 + (int)sizeof(char))==10);
    CHECK(25, unevaluated(&choose)==0 && choose==spin);
    return 0;
}

#ifndef BOS_REFERENCE
static struct Tail { int n; char bytes[]; } tail={3, {'x','y','z'}};
static int original_model(int choose, char *unknown){
    char a[5], b[9], rows[4][6];
    int vla[choose+10];
    volatile int v=choose, cursor=0;
    ALL(31, a + (2*3-5), 4,4,4,4);
    ALL(32, ((char *)&data.part[2].bytes + (3-1)), 10,3,10,3);
    ALL(33, ((char *)&data.part[2].bytes[2]-1), 11,4,11,4);
    ALL(34, (choose ? a+1 : b+2), 7,7,4,4);
    ALL(35, (choose ? a+1 : b+2)+1, 6,6,3,3);
    ALL(36, (choose ? a+1 : unknown), UNKNOWN,UNKNOWN,0,0);
    ALL(37, (v ? a+1 : b+2), UNKNOWN,UNKNOWN,0,0);
    ALL(38, ((choose ? &data.part[1] : &data.part[2])->bytes), 24,5,12,5);
    ALL(39, rows[1], 18,6,18,6);
    ALL(40, (a ?: b), 5,5,5,5);
    ALL(41, (cursor++, a), UNKNOWN,UNKNOWN,0,0);
    ALL(42, (v, a), UNKNOWN,UNKNOWN,0,0);
    ALL(43, does_not_link(), UNKNOWN,UNKNOWN,0,0);
    ALL(44, a + choose, UNKNOWN,UNKNOWN,0,0);
    ALL(45, vla, UNKNOWN,UNKNOWN,0,0);
    ALL(46, &tail, 7,7,7,7);
    ALL(47, tail.bytes + 1, 2,2,2,2);
    ALL(48, &((struct Part){0}).bytes[3], 5,2,5,2);
    ALL(49, (int[5]){0}+2, 12,12,12,12);
    ALL(50, a+((int)1/0), UNKNOWN,UNKNOWN,0,0);
    ALL(51, a+(2147483647+1), UNKNOWN,UNKNOWN,0,0);
    ALL(52, a+(((unsigned __int128)1)<<100), UNKNOWN,UNKNOWN,0,0);
    ALL(53, &(unknown[2]), UNKNOWN,UNKNOWN,0,0);
    ALL(54, ((char *)&data)+sizeof data, 0,0,0,0);
    ALL(55, ((char *)&data.part[2].bytes)+5, 7,0,7,0);
    ALL(56, ((struct Part *)unknown)->bytes, UNKNOWN,UNKNOWN,0,0);
    CHECK(57, cursor==0);
    return 0;
}
#endif

int main(int argc, char **argv){
    int result=common(argc,argv[0]);
#ifndef BOS_REFERENCE
    if(!result)result=original_model(argc,argv[0]);
#endif
    return result;
}
