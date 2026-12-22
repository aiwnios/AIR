#include <assert.h>
#include <pthread.h>
#include <stddef.h>

int generic_tests(void),native_generic_tests(void);
void *count_record(void *);
unsigned count_record_after(void);

int main(void) {
    assert(!generic_tests()&&!native_generic_tests());
    pthread_t workers[4];
    for(size_t i=0;i<4;++i)assert(!pthread_create(&workers[i],NULL,count_record,NULL));
    for(size_t i=0;i<4;++i){
        void *error;
        assert(!pthread_join(workers[i],&error)&&!error);
    }
    assert(count_record_after()==16000);
    return 0;
}
