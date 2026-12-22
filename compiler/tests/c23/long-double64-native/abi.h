#ifndef AIR_TEST_LONG_DOUBLE64_ABI_H
#define AIR_TEST_LONG_DOUBLE64_ABI_H
struct l64_pair { long double x,y; };
struct l64_mixed { int tag; long double x; };
struct l64_large { long double x[3]; };
typedef long double _Complex l64_complex;

long double air_direct(float, double, long double);
long double host_direct(float, double, long double);
struct l64_pair air_pair(struct l64_pair, struct l64_mixed);
struct l64_pair host_pair(struct l64_pair, struct l64_mixed);
struct l64_mixed air_mixed(struct l64_mixed);
struct l64_mixed host_mixed(struct l64_mixed);
struct l64_large air_large(struct l64_large);
struct l64_large host_large(struct l64_large);
l64_complex air_complex(l64_complex);
l64_complex host_complex(l64_complex);
long double air_var(int, ...);
long double host_var(int, ...);
int air_check_host(void);
#endif
