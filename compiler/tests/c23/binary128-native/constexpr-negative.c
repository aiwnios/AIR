constexpr _Float16 integer_exponent = 65536; /* expect-error */
constexpr _Float16 negative_exponent = -65536; /* expect-error */
constexpr _Float16 integer_precision = 65505; /* expect-error */
constexpr __bf16 half_precision = (_Float16)1.0009765625; /* expect-error */
constexpr __bf16 half_maximum = (_Float16)0x1.ffcp15; /* expect-error */
constexpr _Float16 bfloat_overflow = (__bf16)0x1p16; /* expect-error */
constexpr _Float16 bfloat_underflow = (__bf16)0x1p-25; /* expect-error */
