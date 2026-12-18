int main(void) {
    unsigned short s[] = "A" u"𝄞";
    unsigned int u[] = U"𝄞Ω";
    static_assert(sizeof("A" u"𝄞") == 8);
    static_assert(U'Ω' == 0x3a9);
    static_assert(_Generic(L'q',int: 1,unsigned short: 1,default: 0));
    return s[0]!=65 || s[1]!=0xd834 || s[2]!=0xdd1e || s[3] ||
           u[0]!=0x1d11e || u[1]!=0x3a9 || u[2];
}
