typedef int Array[2][3];
static const Array constant_table = {{1,2,3}, {4,5,6}};
static volatile Array volatile_table;
typedef typeof_unqual(constant_table) Unqual;
static Unqual writable;
static_assert(_Generic(typeof(constant_table), const int[2][3]:1, default:0));
static_assert(_Generic(&constant_table[0][0], const int *:1, default:0));
static_assert(_Generic(&volatile_table[0][0], volatile int *:1, default:0));
static_assert(_Generic(typeof(writable), int[2][3]:1, default:0));

static const volatile _Atomic int atomic_table[2][3];
typedef typeof_unqual(atomic_table) AtomicRows;
static AtomicRows atomic_values;
static_assert(_Generic(typeof(atomic_values), _Atomic int [2][3]:1, default:0));

static const int *const ptr_table[2];
typedef typeof_unqual(ptr_table) Pointers;
static Pointers pointers;
static_assert(_Generic(typeof(pointers), const int *[2]:1, default:0));

static struct Bits { unsigned int bits:3; } state;
typedef typeof(+state.bits) Promoted;
typedef typeof((0,state.bits)) CommaType;

int main(void){
  writable[0][0] = 8;
  atomic_values[0][0] = writable[0][0];
  pointers[1] = &constant_table[0][0];
  return atomic_values[0][0] + *pointers[1] != 9;
}

#ifdef INVALID
typeof(state.bits) invalid;
typeof_unqual(((state.bits))) invalid_unqual;
__typeof__(state.bits) invalid_gnu;
#endif
