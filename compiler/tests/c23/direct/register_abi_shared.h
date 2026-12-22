struct IJ { long i,j; };
struct MF { long i; float f; };
struct EE { double a,b; };
struct MF after_sse(double,double,double,double,double,double,double,double,
                    struct MF,long,struct IJ);
struct EE after_gp(long,long,long,long,long,long,struct MF,double,struct IJ);
typedef struct IJ (*PairCB)(long,long,long,long,long,struct IJ,long);
struct IJ by_callback(PairCB cb,struct IJ x);
