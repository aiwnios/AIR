static const int immutable = 3;
static volatile int touched = 5;
static _Atomic int counter = 7;

extern int unqualified;
extern typeof((const int) immutable) unqualified;
extern typeof((0, immutable)) unqualified;
extern typeof(+immutable) unqualified;
extern typeof(1 ? immutable : immutable) unqualified;
extern typeof(touched = 42) unqualified;
extern typeof(++touched) unqualified;
extern typeof(counter++) unqualified;
extern typeof((_Atomic int) counter) unqualified;

extern const int lvalue;
extern typeof(immutable) lvalue;
extern typeof((const int){1}) lvalue;

extern const int *points_to_const;
extern typeof((const int *const) &immutable) points_to_const;

static int calls;
static int increment(void){return ++calls;}

int main(void){
  int n=2; int a[n],b[n]; int (*p)[n]=&a;
  typedef typeof((increment(), p=&b)) Alias;
  if(p!=&b||calls!=1)return 1;
  p=&a;
  Alias independent=&a;
  if(independent!=&a||p!=&a||calls!=1)return 2;
  (void)sizeof(typeof(p=&b));
  if(p!=&a)return 3; /* The pointer has a fixed size. */
  unsigned long bytes=sizeof(typeof(*(p=&b)));
  if(p!=&b||bytes!=sizeof(b))return 4;
  return immutable != 3 || touched != 5 || counter != 7;
}
