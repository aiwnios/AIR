struct item { int x; int y; };
struct holder { int value; struct item grid[2][4]; char flex[]; };
#define off(m) __builtin_offsetof(struct holder,m)
_Static_assert(off(grid[1][2].y)==56, "constant");
static int container_with_runtime_index(void);
int main(void) {
    int i=1,j=2;
    unsigned long n=off(grid[i++][j++].y);
    if(n!=56||i!=2||j!=3) return 1;
    return off(flex[j++])!=71 || j!=4 || container_with_runtime_index();
}

/* The shape used by Linux rbtree_latch: container_of on a member array
   indexed at runtime. Its type check is unevaluated, even with idx++. */
#define owner_of(p, type, member) ({ \
    void *m_ptr = (void *)(p); \
    _Static_assert(__builtin_types_compatible_p(typeof(*(p)), \
        typeof(((type *)0)->member)), "invalid member pointer"); \
    (type *)(m_ptr - __builtin_offsetof(type,member)); \
})
struct latch_element { int key; long payload; };
struct latch_record { char alignment; struct latch_element node[2]; long tail; };
static int container_with_runtime_index(void) {
    struct latch_record record = { .alignment = 1, .tail = 99 };
    for(int i=0;i<2;i++){
        struct latch_element *p=&record.node[i];
        int idx=i;
        struct latch_record *owner=owner_of(p,struct latch_record,node[idx++]);
        if(owner!=&record || owner->tail!=99 || idx!=i+1)return 1;
    }
    return 0;
}
