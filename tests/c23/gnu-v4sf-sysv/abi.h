typedef float V4F __attribute__((__vector_size__(16)));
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
