#include <stddef.h>
static const char ordinary[]="a" "" "b";
static const wchar_t wide[]="a" L"b" "c" L"\u00e9";
static const unsigned short utf16[]="a" u"b" "\U0001f642" u"c";
static const unsigned utf32[]=U"a" "b" U"\U0001f642" "c";
static const unsigned char utf8[]="a" u8"b" "\u00e9" u8"c";
int main(void) {
    return !(sizeof ordinary==3 && ordinary[1]=='b' && ordinary[2]==0 &&
             sizeof wide/sizeof(*wide)==5 && wide[0]=='a' && wide[1]=='b' && wide[2]=='c' &&
             wide[3]==0xe9 && wide[4]==0 &&
             sizeof utf16/sizeof(*utf16)==6 && utf16[1]=='b' && utf16[2]==0xd83d &&
             utf16[3]==0xde42 && utf16[4]=='c' && utf16[5]==0 &&
             sizeof utf32/sizeof(*utf32)==5 && utf32[1]=='b' && utf32[2]==0x1f642 &&
             utf32[3]=='c' && utf32[4]==0 &&
             sizeof utf8==6 && utf8[1]=='b' && utf8[2]==0xc3 && utf8[3]==0xa9 &&
             utf8[4]=='c' && utf8[5]==0);
}
