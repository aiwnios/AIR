int f(unsigned key) { switch (key) { case -1: return 1; case ~0u: return 2; } return 3; }
