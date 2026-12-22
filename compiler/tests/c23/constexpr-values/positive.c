struct value { int a; float b; unsigned char data[3]; };
constexpr struct value original={3,1.25f,{5,7,9}};
constexpr struct value copy=original;
constexpr struct value second_copy=copy;
constexpr float selected=second_copy.b;
constexpr int promoted=(int)5.0;
constexpr float exact=0x1p24;
constexpr double quiet=__builtin_nanf("");
constexpr unsigned char utf8[]=u8"\x00\xff";
constexpr signed char ordinary[]="\x7f\x80";

constexpr int translation_unit_local=10;
extern const int translation_unit_local;
const int *different_address(void);

int main(void)
{
    constexpr struct value local=second_copy;
    constexpr float local_selected=local.b;
    struct value automatic=local;
    return different_address()==&translation_unit_local || *different_address()!=15 ||
           translation_unit_local!=10 || automatic.a!=3 || automatic.b!=1.25f || automatic.data[1]!=7 ||
           selected!=1.25f || local_selected!=1.25f ||
           promoted!=5 || exact!=16777216.f || quiet==quiet ||
           utf8[1]!=255 || ordinary[1]!=-128;
}
