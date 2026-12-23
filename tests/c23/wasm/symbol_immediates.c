/* Numeric i64 immediates that must stay numbers. Several of these used to be
 * read as AIR_WASM_TABLE_ADDR_BASE + symbol id by the Wasm object emitter:
 * 0x7FFF000000000000 is the old base itself and 0x7FFF000000000001 aliases
 * symbol 1, while 0x800000000000002a is the reported reproducer. */
unsigned long long numeric_high(void)   { return 0x800000000000002aULL; }
unsigned long long numeric_control(void){ return 0x400000000000002aULL; }
unsigned long long numeric_base(void)   { return 0x7FFF000000000000ULL; }
unsigned long long numeric_base_1(void) { return 0x7FFF000000000001ULL; }
unsigned long long numeric_base_42(void){ return 0x7FFF00000000002aULL; }
unsigned long long numeric_sign(void)   { return 0x8000000000000000ULL; }
unsigned long long numeric_all(void)    { return 0xFFFFFFFFFFFFFFFFULL; }
unsigned long long numeric_max(void)    { return 0x7FFFFFFFFFFFFFFFULL; }
unsigned long long numeric_hi32(void)   { return 0xFFFFFFFF00000000ULL; }
