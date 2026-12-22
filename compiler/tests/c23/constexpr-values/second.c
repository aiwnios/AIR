constexpr int translation_unit_local=15;
extern const int translation_unit_local;

const int *different_address(void) { return &translation_unit_local; }
