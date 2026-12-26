#ifndef TEST_SYSV_OVERALIGNED_H
#define TEST_SYSV_OVERALIGNED_H
#if __STDC_VERSION__ >= 202311L
#define MEMBER_ALIGN(n) alignas(n)
#else
#define MEMBER_ALIGN(n) _Alignas(n)
#endif
typedef unsigned long W;
typedef struct { MEMBER_ALIGN(32) W v[4]; } B;
typedef union { MEMBER_ALIGN(64) W v[8]; unsigned char bytes[64]; } C;
typedef struct { MEMBER_ALIGN(128) W v[16]; } D;
#if __STDC_VERSION__ >= 202311L
static_assert(alignof(B)==32 && alignof(C)==64 && alignof(D)==128);
#endif
#define PARAMS W a,W b,W c,W d,W e,W f,W stack,B x,W gap,C y,W end
W call_body(PARAMS);
W entry(PARAMS);
W scan(W a,W b,W c,W d,W e,W f,W s,B named,...);
D transform(B x,D y,C z);
int phases(void);
int exercise(W n);
int aligned(const void *,W);
#endif
