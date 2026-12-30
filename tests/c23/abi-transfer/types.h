#ifndef TEST_ABI_TRANSFER_H
#define TEST_ABI_TRANSFER_H
typedef unsigned long U;
typedef unsigned __int128 W;
typedef struct {U x,y;} II;
typedef struct {double x,y;} DD;
typedef struct {U x; double y;} ID;
typedef struct {double x; U y;} DI;
typedef struct {U x,y,z;} III;
II get_i(U,U); ID get_id(double,U); DI get_di(U,double); DD get_d(double,double);
II consume(II); ID consume_id(ID); DD consume_dd(DD); W wide(W,W);
II direct(U,U); II swapped(U,U); ID mixed(double,U); DI mixtwo(U,double);
DD doubles(double,double); II pass_pair(II); DD pass_double(DD); ID pass_mix(ID);
W pass_wide(W,W); W cross(W,W); II branch_p(int,II); W sumw(W,W);
II duplicate(U); II indirect(II(*)(U,U),U,U); W pressure(W,W,W,U,U);
II partial(II,U); II escape(II); II vol(II); II twice(II,II);
III hidden(III,U); void touch(II*); U observation(II);
#endif
