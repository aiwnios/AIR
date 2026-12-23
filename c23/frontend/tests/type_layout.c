/* Compile-only C23 declaration and LP64 ABI regression. */
typedef int I;
typedef int (*action)(I, int [static 2]);
typedef action table[7];
typedef int (*(*factory)(int))[3];
static_assert(sizeof(table)==56);
static_assert(sizeof(int (*)[3])==8);
static_assert(sizeof(int[2][3])==24);
static_assert(sizeof(int (*[2])(double))==16);
static_assert(sizeof(int (*(*[3])(float))[6])==24);
struct Link { struct Link *next; int flags; unsigned char bytes[]; };
static_assert(sizeof(struct Link)==16);
struct Fields { char marker; unsigned int low:3, high:5; int value; };
static_assert(sizeof(struct Fields)==8);
struct Barrier { char marker; unsigned :0; char end; };
static_assert(sizeof(struct Barrier)==5);
union U { char bytes[13]; unsigned long word; };
static_assert(sizeof(union U)==16);
enum Access : unsigned short { Read=1, Write=2, All=Read|Write };
static_assert(sizeof(enum Access)==2);
static_assert(All==3);
static_assert(sizeof(unsigned _BitInt(9))==2);
static_assert(sizeof(typeof_unqual((const long)1))==8);
int consume(int values[static const 2], int op(int), int (*m)[3]) {
    static_assert(sizeof(values)==8);
    static_assert(sizeof(op)==8);
    return (*m)[0] + op(values[1]);
}
