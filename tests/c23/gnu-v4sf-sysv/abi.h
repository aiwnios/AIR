typedef float V4F __attribute__((__vector_size__(16)));
typedef double V2D __attribute__((__vector_size__(16)));
typedef char V16C __attribute__((__vector_size__(16)));
typedef short V8S __attribute__((__vector_size__(16)));
typedef unsigned short V8U __attribute__((__vector_size__(16),__aligned__(2)));
typedef int V4I __attribute__((__vector_size__(16),__aligned__(4)));
typedef long long V2I __attribute__((__vector_size__(16),__aligned__(1)));
union Split { V4F vector; float lane[4]; };
struct Single { V4F vector; };
struct Large { long marker; V4F vector; };

_Static_assert(sizeof(V4F) == 16 && _Alignof(V4F) == 16, "V4SF layout");
_Static_assert(sizeof(union Split) == 16 && _Alignof(union Split) == 16, "union layout");
_Static_assert(sizeof(struct Large) == 32 && _Alignof(struct Large) == 16, "record layout");

V4F transform(float, V4F, long, double, V4F, float);
V4F identity(V4F);
typedef V4F (*Transform)(float, V4F, long, double, V4F, float);
struct Single single(struct Single);
union Split split(union Split);
struct Large large(struct Large);
V4F exhaust(long,long,long,long,long,long,long,
            float,V4F,double,V4F,float,V4F,double,V4F,
            float,V4F,long,V4F,double);
V4F named_variadic(V4F, long, ...);
V2D unnamed_vectors(int, ...);
struct Single unnamed_single(int, ...);
unsigned vector_ge(const V16C *,const V16C *);
unsigned vector_eq16(const V8U *,const V8U *);
unsigned vector_eq32(const V4I *,const V4I *);
unsigned vector_builtins(const V2I *,const V8S *);
V2I vector_asm(V2I);
unsigned long vector_asm_mixed(V2I,unsigned long);
