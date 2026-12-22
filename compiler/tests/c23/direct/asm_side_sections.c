long side_section_probe(long value) {
    // The native add occupies measured .text; the side relocation refers back
    // to this exact site. The next two templates have no primary code bytes.
    asm volatile("1: addq $2,%0\n"
                 ".pushsection .discard.air,\"a\"\n"
                 ".long 1b - .\n"
                 ".popsection" : "+r"(value));
    asm volatile(".pushsection .discard.air,\"a\"\n"
                 ".ascii \"AIR0\"\n"
                 ".popsection");
    asm volatile(".pushsection .discard.air,\"a\"\n"
                 ".pushsection .discard.air.nested,\"a\"\n"
                 ".ascii \"nested\"\n"
                 ".popsection\n"
                 ".ascii \"AIR1\"\n"
                 ".popsection");
    return value * 3 + 1;
}

int main(void) {
    return side_section_probe(17) != 58;
}
