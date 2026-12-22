// HolyC record layout probe. HolyC packs members consecutively (no C ABI
// padding) and union alternatives overlap; the expected offsets below are
// exact, so this checks both the bootstrap parser and the self-hosted path.
// Members are observed through the object's bytes because HolyC does not
// provide an offsetof and taking the address of a class-typed member is not
// an offset query.
class CReflectA {
  U8i c;
  I64i i;
  I32i w;
};
class CReflectB {
  CReflectA a;
  U16i s[3];
  CReflectA *p;
};
class CReflectU {
  union {
    I64i x;
    U8i bytes[8];
  };
  I32i tail;
};

U0 CheckReflectionLayout() {
  CReflectB b;
  CReflectU u;
  U8i *raw, *expected_bytes;
  I64i expected, i;
  if (sizeof(CReflectA) != 13) ExitAiwnios(91);
  if (sizeof(CReflectB) != 27) ExitAiwnios(92);
  raw = (U8i *)&b;
  for (i = 0; i != sizeof(b); ++i) raw[i] = 0;
  b.a.c = 0x11;
  b.a.i = 0x1122334455667788;
  b.a.w = 0x12345678;
  b.s[0] = 0x44; b.s[1] = 0x55; b.s[2] = 0x66;
  b.p = (CReflectA *)&b;
  if (raw[0] != 0x11) ExitAiwnios(93);           // a.c at 0
  if (raw[1] != 0x88 || raw[8] != 0x11) ExitAiwnios(94); // a.i at 1
  if (raw[9] != 0x78 || raw[12] != 0x12) ExitAiwnios(95); // a.w at 9
  if (raw[13] != 0x44 || raw[15] != 0x55 || raw[17] != 0x66) ExitAiwnios(96); // s at 13, stride 2
  if (sizeof(b.s) != 6) ExitAiwnios(97);
  expected = (I64i)&b;
  expected_bytes = (U8i *)&expected;
  for (i = 0; i != 8; ++i)
    if (raw[19 + i] != expected_bytes[i]) ExitAiwnios(98); // p at 19
  if (sizeof(CReflectU) != 12) ExitAiwnios(99);
  raw = (U8i *)&u;
  for (i = 0; i != sizeof(u); ++i) raw[i] = 0;
  u.x = 0x1122334455667788;
  if (raw[0] != 0x88 || raw[7] != 0x11) ExitAiwnios(100);
  u.bytes[0] = 0xAA;
  if (u.x != 0x11223344556677AA) ExitAiwnios(101); // union alternatives at 0
  u.tail = 0x55667788;
  if (raw[8] != 0x88 || raw[11] != 0x55) ExitAiwnios(102); // tail at 8
  "REFLECTION_HOLYC_LAYOUT_OK\n";
}
CheckReflectionLayout;
