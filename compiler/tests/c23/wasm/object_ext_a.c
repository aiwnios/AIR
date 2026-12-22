/* Cross-TU data symbols: TU A references what TU B defines. */
extern long counter;
extern const char *greeting;
long read_counter(void) { return counter; }
long first(void) { return greeting[0]; }
