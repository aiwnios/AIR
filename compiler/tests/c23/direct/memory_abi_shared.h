struct Big { double a; long b; char c[40]; };
struct __attribute__((packed)) Wire { char tag; long data; };
struct Aligned { _Alignas(16) double a; long b; char c[40]; };
struct Big fbig(long,long,long,long,long,long,long,struct Big,double);
struct Wire fwire(struct Wire,struct Wire,long);
struct Aligned falign(long,long,long,long,long,long,long,struct Aligned,long);
