I64 ScalarAdd(I64 a, I64 b) { return a + b; }
I64 ScalarSub(I64 a, I64 b) { return a - b; }
I64 ScalarMul(I64 a, I64 b) { return a * b; }
I64 ScalarAnd(I64 a, I64 b) { return a & b; }
I64 ScalarOr(I64 a, I64 b) { return a | b; }
I64 ScalarXor(I64 a, I64 b) { return a ^ b; }

U64 UnsignedFallback(U64 a, U64 b) { return (a + b) ^ (a & b); }
I64 NarrowFallback(I16 a, I16 b) { return a + b; }

"scalar:Add:%d\n", ScalarAdd(19, 5);
"scalar:Sub:%d\n", ScalarSub(-12, 10);
"scalar:Mul:%d\n", ScalarMul(-13, 10);
"scalar:And:%d\n", ScalarAnd(-1, 65536);
"scalar:Or:%d\n", ScalarOr(-8, 3);
"scalar:Xor:%d\n", ScalarXor(-7, 60);
"unsigned:%d\n", UnsignedFallback(19, 5);
"narrow:%d\n", NarrowFallback(-32768, 32767);
ExitAiwnios;
