#include <stdatomic.h>
static atomic_uchar x=250;
static atomic_flag flag=ATOMIC_FLAG_INIT;
int main(void) {
  unsigned char expect;
  if (atomic_fetch_add(&x,8)!=250 || atomic_load(&x)!=2) return 1;
  if (atomic_exchange(&x,13)!=2 || atomic_fetch_or(&x,0x80)!=13) return 2;
  if (atomic_fetch_and(&x,15)!=141 || atomic_fetch_xor(&x,3)!=13) return 3;
  atomic_thread_fence(memory_order_seq_cst);
  atomic_signal_fence(memory_order_acq_rel);
  if (atomic_fetch_sub_explicit(&x,1,memory_order_relaxed)!=14 || atomic_load(&x)!=13) return 4;
  expect=0;
  if (atomic_compare_exchange_weak(&x,&expect,7) || expect!=13) return 5;
  if (!atomic_compare_exchange_strong_explicit(&x,&expect,7,memory_order_seq_cst,memory_order_acquire) || atomic_load(&x)!=7) return 6;
  if (atomic_flag_test_and_set(&flag) || !atomic_flag_test_and_set_explicit(&flag,memory_order_acquire)) return 7;
  atomic_flag_clear(&flag);
  return atomic_flag_test_and_set(&flag)?8:0;
}
