void f(int x) { switch(x) { case 0: ++x; [[fallthrough]]; default: (void)x; } }
