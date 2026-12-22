typedef struct { union { int *kernel; int *user; }; unsigned is_kernel:1; } sock_t;
typedef sock_t bpf_t;
union U { long l; int i; int *ptr; sock_t sock; };
static union U literal=(union U)42;
static int target;
static union U pointer=(union U)&target;
static sock_t translate(bpf_t p) { return (sock_t)p; }
int main(void) {
    bpf_t b={.kernel=&target,.is_kernel=1};
    int i=10;
    union U u=(union U)i++;
    union U s=(union U)translate(b);
    return u.i!=10 || i!=11 || literal.i!=42 || pointer.ptr!=&target ||
           s.sock.kernel!=&target || !s.sock.is_kernel;
}
