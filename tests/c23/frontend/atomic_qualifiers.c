typedef int Fn(void);
typedef int Arr[3];
typedef _Atomic(int) AtomicInt;
typedef const int Qualified;
struct delayed;
_Atomic(struct delayed) *pointer_to_atomic_incomplete;
struct delayed { int element; };

extern _Atomic(Fn *) atomic_callback;
extern int *_Atomic atomic_pointer;
extern _Atomic(int *) atomic_pointer;
extern const _Atomic(int) qualified_value;
extern _Atomic const int qualified_value;

static int load(int ptr[_Atomic]){
  static_assert(_Generic(typeof(ptr), int *_Atomic:1, default:0));
  return *ptr;
}
int main(void){int n=9;return load(&n)!=9;}

#ifdef INVALID
_Atomic Fn invalid_qual_function;
_Atomic(Fn) invalid_spec_function;
_Atomic Arr invalid_qual_array;
_Atomic(int[3]) invalid_spec_array;
_Atomic(AtomicInt) invalid_atomic;
_Atomic(Qualified) invalid_const;
typedef int *RestrictPtr;
_Atomic(RestrictPtr restrict) invalid_restrict;
int invalid_parameter_slot[_Atomic 2];
void invalid_inner_slot(int a[2][_Atomic 2]);
#endif
