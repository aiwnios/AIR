enum Wide : unsigned long { Small=1, Large=0x100000000 };
enum Wide : unsigned long { Large=0x100000000, Small=1 };
struct List { struct List *next; union { int num; char byte; }; };
struct List { struct List *next; union { int num; char byte; }; };
static_assert(Large>0xffffffff);
