#include <assert.h>
#include <pthread.h>
#include <stddef.h>
int flag_values(void);
_Bool query(size_t, void *);
void *count_locked(void *);
unsigned count_after(void), lock_bytes_after(void);

int main(void) {
    _Alignas(16) unsigned char storage[32] = {0};
    for(size_t n=0;n<17;++n)
        for(size_t i=0;i<8;++i)
            assert(query(n,storage+i)==__atomic_is_lock_free(n,storage+i));
    assert(!flag_values());
    pthread_t workers[4];
    for (size_t i=0; i<4; ++i) assert(!pthread_create(&workers[i], NULL, count_locked, NULL));
    for (size_t i=0; i<4; ++i) assert(!pthread_join(workers[i], NULL));
    assert(count_after()==40000 && lock_bytes_after()==0x65432100);
    return 0;
}
