/* Two-TU object link fixture: TU A calls helper from TU B. */
long helper(long);
long entry(long x) { return helper(x) + 1; }
