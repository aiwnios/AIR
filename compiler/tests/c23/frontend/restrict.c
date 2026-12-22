/* Type qualifiers belong to the pointer at the correct derivation. */
typedef int *Array[2][3];
typedef int Plain[2];
typedef int (*Proc)(void);
typedef Proc ProcArray[2];
struct incomplete;
static void *restrict compatible_void;
static struct incomplete *restrict compatible_incomplete;
static int (*restrict matrix)[2];
static Array restrict table;
static Array unqualified_table;

static_assert(_Generic(typeof(table), int *restrict [2][3]:1, default:0));
static_assert(_Generic(typeof(unqualified_table), int * [2][3]:1, default:0));
static_assert(_Generic(typeof_unqual(table), int * [2][3]:1, default:0));
static_assert(_Generic(typeof(matrix), int (*restrict)[2]:1, default:0));

static int sum(int p[restrict 2], int *restrict q[restrict 2]){
  static_assert(_Generic(typeof(p), int *restrict:1, default:0));
  static_assert(_Generic(typeof(q), int *restrict *restrict:1, default:0));
  auto restrict inferred = p;
  static_assert(_Generic(typeof(inferred), int *restrict:1, default:0));
  return inferred[0] + *q[1];
}
int main(void){
  int input[2]={11, 13}, second=18;
  int *ptrs[2]={&input[1], &second};
  return sum(input, ptrs)!=29;
}

#ifdef INVALID
int restrict scalar;
restrict struct tag;
Proc restrict proc;
typedef ProcArray restrict proc_array;
typedef Plain restrict scalar_array;
int not_parameter[restrict 2];
void non_outer(int p[2][restrict 3]);
void pointed_array(int (*p)[restrict 3]);
int invalid_auto(void){auto restrict value = 0;return value;}
#endif
