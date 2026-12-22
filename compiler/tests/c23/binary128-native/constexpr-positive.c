constexpr _Float16 half_maximum = 65504;
constexpr _Float16 half_negative_maximum = -65504;
constexpr _Float16 half_power_of_two = 32768;
constexpr __bf16 bfloat_wider_range = 65536;
constexpr __bf16 widened = (_Float16)1.0078125;
constexpr _Float16 narrowed = (__bf16)1.0078125;
constexpr _Float16 half_minimum = (__bf16)0x1p-24;
constexpr __bf16 half_subnormal = (_Float16)0x1p-24;
constexpr __bf16 rounded_explicitly = (__bf16)(_Float16)1.0009765625;
constexpr _Float16 negative_zero = (__bf16)-0.0;
constexpr __bf16 quiet_nan = (_Float16)__builtin_nanf("");
constexpr _Float16 infinity = (__bf16)__builtin_inff();

int main(void) {
    return (float)half_maximum != 65504.0f ||
           (float)half_negative_maximum != -65504.0f ||
           (float)half_power_of_two != 32768.0f ||
           (float)bfloat_wider_range != 65536.0f ||
           (float)widened != 1.0078125f ||
           (float)narrowed != 1.0078125f ||
           (float)half_minimum != 0x1p-24f ||
           (float)half_subnormal != 0x1p-24f ||
           (float)rounded_explicitly != 1.0f ||
           !__builtin_signbit((float)negative_zero) ||
           !__builtin_isnan((float)quiet_nan) ||
           !__builtin_isinf((float)infinity);
}
