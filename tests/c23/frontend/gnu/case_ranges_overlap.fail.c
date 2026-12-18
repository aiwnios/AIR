int f(unsigned v) {
    switch (v) { case ~4u ... ~0u: return 1; case -1: return 2; }
    return 0;
}
