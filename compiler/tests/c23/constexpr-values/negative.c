constexpr unsigned char ordinary[]="\x00\xff"; /* expect-error */
constexpr signed char utf8[]=u8"\x00\xff"; /* expect-error */
constexpr int not_an_ice=5.0; /* expect-error */
constexpr float inexact=0x1.ffffffp0; /* expect-error */
constexpr float signaling_conversion=__builtin_nans(""); /* expect-error */
constexpr float _Complex narrowing=__builtin_complex(0.0,0x1.ffffffp0); /* expect-error */
void continued(void)
{
    (void)(constexpr char []){u8"\xff"}; /* expect-error */
    (void)(constexpr int){2.0}; /* expect-error */
}
