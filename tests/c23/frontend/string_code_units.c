/* Character arrays, optional braces, and qualified wide code units. */
typedef __CHAR8_TYPE__ U8;
static_assert(_Generic((U8)0,unsigned char:1,default:0));
static const char text[] = u8"A";
static const signed char signed_text[] = { u8"A" };
static U8 bytes[] = "A" u8"é";
static const unsigned short pairs[] = u"𝄞";
static const unsigned int scalars[] = U"𝄞";
static const __WCHAR_TYPE__ wide[] = { L"Ω" };
int main(void) {
    char local[1] = { u8"Q" };
    struct { U8 s[2]; } record = { .s=u8"A" };
    return text[0]!=65 || signed_text[0]!=65 || local[0]!=81 ||
        record.s[0]!=65 || record.s[1] || sizeof(bytes)!=4 ||
        bytes[1]!=0xc3 || bytes[2]!=0xa9 || bytes[3] ||
        pairs[0]!=0xd834 || pairs[1]!=0xdd1e || pairs[2] ||
        scalars[0]!=0x1d11e || scalars[1] || wide[0]!=0x3a9 || wide[1];
}
