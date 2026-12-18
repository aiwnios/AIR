#include <stddef.h>

size_t tls_object_size = sizeof (thread_local int){1};
size_t static_tls_size = sizeof (static thread_local int){2};
static int calls;
static int address_target;
static int increment(void) { return ++calls; }
static int *tls(void) { return &(static thread_local int){3}; }

int main(void) {
    size_t array_size=sizeof (static const int[]){1,2,3};
    size_t exact=sizeof (constexpr float){2.0};
    size_t automatic=sizeof (int){increment()};
    size_t constant=sizeof (static int){0 ? increment() : 1};
    size_t addresses=sizeof (static int *[2]){&address_target, 0};
    size_t nested=sizeof (static int *){&(static int){9}};
    size_t large=sizeof (static char[1UL << 30]){1};
    int *p=tls();
    *p=4;
    return !(tls_object_size==sizeof(int) && static_tls_size==sizeof(int) &&
             array_size==3*sizeof(int) && exact==sizeof(float) &&
             automatic==sizeof(int) && constant==sizeof(int) &&
             addresses==2*sizeof(int *) && nested==sizeof(int *) &&
             large==(1UL << 30) && !calls && p==tls() && *tls()==4);
}
