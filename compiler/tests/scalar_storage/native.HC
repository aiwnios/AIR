I64 RefReadI8(I8 *p) { return p[-1]; }
I64 RefReadU8(U8 *p) { return p[-1]; }
I64 RefReadI16(I16 *p) { return p[-1]; }
I64 RefReadU16(U16 *p) { return p[-1]; }
I64 RefReadI32(I32 *p) { return p[-1]; }
I64 RefReadU32(U32 *p) { return p[-1]; }
I64 RefReadI64(I64 *p) { return p[-1]; }
U64 RefReadU64(U64 *p) { return p[-1]; }
U0 RefWriteI8(I8 *p, I8 v) { p[1]=v; }
U0 RefWriteU8(U8 *p, U8 v) { p[1]=v; }
U0 RefWriteI16(I16 *p, I16 v) { p[1]=v; }
U0 RefWriteU16(U16 *p, U16 v) { p[1]=v; }
U0 RefWriteI32(I32 *p, I32 v) { p[1]=v; }
U0 RefWriteU32(U32 *p, U32 v) { p[1]=v; }
U0 RefWriteI64(I64 *p, I64 v) { p[1]=v; }
U0 RefWriteU64(U64 *p, U64 v) { p[1]=v; }

I64 RefExtendI8(U64 x) { I8 t=x; return t; }
U64 RefExtendU8(U64 x) { U8 t=x; return t; }
I64 RefExtendI16(U64 x) { I16 t=x; return t; }
U64 RefExtendU16(U64 x) { U16 t=x; return t; }
I64 RefExtendI32(U64 x) { I32 t=x; return t; }
U64 RefExtendU32(U64 x) { U32 t=x; return t; }

I64 RefTruthEffects=0;
I64 RefTruthEffect() { RefTruthEffects++; return 7; }
I64 RefTruthNotF64(F64 x) { return !x; }
I64 RefTruthNotI64(I64 x) { return !x; }
I64 RefTruthNotU64(U64 x) { return !x; }
I64 RefTruthAnd(F64 x) { return x && RefTruthEffect(); }

U0 CheckTruth() {
  U64 spec[8];
  I64 i;
  spec[0]=0; spec[1]=0x8000000000000000;
  spec[2]=0x7ff8000000000042; spec[3]=0xfff8000000000042;
  spec[4]=0x7ff0000000000000; spec[5]=0xfff0000000000000;
  spec[6]=1; spec[7]=0x8000000000000001;
  for(i=0;i<8;i++) {
    U64 raw=spec[i];
    F64 x=raw(F64);
    if(RefTruthNotF64(x)!=(i<2) || RefTruthAnd(x)!=(i>=2)) ExitAiwnios(89);
  }
  if(RefTruthEffects!=6 || !RefTruthNotI64(0) || RefTruthNotI64(I64_MIN) ||
     !RefTruthNotU64(0) || RefTruthNotU64(0x8000000000000000)) ExitAiwnios(90);
}

U0 CheckScalarStorage() {
  CheckTruth;
  I8 a[4]; U8 b[4]; I16 c[4]; U16 d[4];
  I32 e[4]; U32 f[4]; I64 g[4]; U64 h[4];
  a[0]=-97; b[0]=233; c[0]=-20003; d[0]=50003;
  e[0]=-1234567890; f[0]=4000000001; g[0]=-400000000001; h[0]=0xfa00000000000000;
  a[1]=13; b[1]=13; c[1]=13; d[1]=13; e[1]=13; f[1]=13; g[1]=13; h[1]=13;
  a[2]=42; b[2]=42; c[2]=42; d[2]=42; e[2]=42; f[2]=42; g[2]=42; h[2]=42;
  a[3]=71; b[3]=71; c[3]=71; d[3]=71; e[3]=71; f[3]=71; g[3]=71; h[3]=71;
  if (RefReadI8(a+1)!=-97 || RefReadU8(b+1)!=233 ||
      RefReadI16(c+1)!=-20003 || RefReadU16(d+1)!=50003 ||
      RefReadI32(e+1)!=-1234567890 || RefReadU32(f+1)!=4000000001 ||
      RefReadI64(g+1)!=-400000000001 || RefReadU64(h+1)!=0xfa00000000000000)
    ExitAiwnios(81);
  RefWriteI8(a+1,-73); RefWriteU8(b+1,187);
  RefWriteI16(c+1,-15555); RefWriteU16(d+1,45001);
  RefWriteI32(e+1,-876543210); RefWriteU32(f+1,3000000001);
  RefWriteI64(g+1,-300000000001); RefWriteU64(h+1,0xea00000000000000);
  if (a[2]!=-73 || b[2]!=187 || c[2]!=-15555 || d[2]!=45001 ||
      e[2]!=-876543210 || f[2]!=3000000001 || g[2]!=-300000000001 || h[2]!=0xea00000000000000)
    ExitAiwnios(82);
  if (a[0]!=-97 || b[0]!=233 || c[0]!=-20003 || d[0]!=50003 ||
      e[0]!=-1234567890 || f[0]!=4000000001 || g[0]!=-400000000001 || h[0]!=0xfa00000000000000)
    ExitAiwnios(83);
  if (a[1]!=13 || b[1]!=13 || c[1]!=13 || d[1]!=13 || e[1]!=13 || f[1]!=13 || g[1]!=13 || h[1]!=13 ||
      a[3]!=71 || b[3]!=71 || c[3]!=71 || d[3]!=71 || e[3]!=71 || f[3]!=71 || g[3]!=71 || h[3]!=71)
    ExitAiwnios(84);
  U64 bits=0xabcdef0180008080;
  if (RefExtendI8(bits)!=-128 || RefExtendU8(bits)!=128 ||
      RefExtendI16(bits)!=-32640 || RefExtendU16(bits)!=32896 ||
      RefExtendI32(bits)!=-2147450752 || RefExtendU32(bits)!=2147516544)
    ExitAiwnios(85);
  bits=0xffffffff7fff7f7f;
  if (RefExtendI8(bits)!=127 || RefExtendU8(bits)!=127 ||
      RefExtendI16(bits)!=32639 || RefExtendU16(bits)!=32639 ||
      RefExtendI32(bits)!=2147450751 || RefExtendU32(bits)!=2147450751)
    ExitAiwnios(86);
  bits=0xaabbccdd00000000;
  if (RefExtendI8(bits)||RefExtendU8(bits)||RefExtendI16(bits)||
      RefExtendU16(bits)||RefExtendI32(bits)||RefExtendU32(bits))
    ExitAiwnios(87);

  // The eager constant-store path must agree with dynamic narrowing.
  I8 z=0xabcdef0180008080;
  U16 q=0xabcdef0180008080;
  I32 d32=0xabcdef0180008080;
  if(z!=-128 || q!=32896 || d32!=-2147450752)
    ExitAiwnios(88);
  "SCALAR_STORAGE_NATIVE_OK\n";
}
CheckScalarStorage;
