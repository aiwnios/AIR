#ifndef AIR_TEST_AGGREGATE_VARARGS_H
#define AIR_TEST_AGGREGATE_VARARGS_H

typedef struct { unsigned first, second; } OneGP;
typedef struct { float first, second; } OneSSE;
typedef struct { unsigned long first, second; } TwoGP;
typedef struct { double first, second; } TwoSSE;
typedef struct { unsigned long i; double d; } GpSse;
typedef struct { double d; unsigned long i; } SseGp;
typedef struct { unsigned long first, second, third; } Memory;
typedef struct __attribute__((packed)) { unsigned char ch; double d; } Packed;
typedef struct { _Alignas(16) double d; unsigned long i, j; } Aligned;
typedef struct { _Alignas(16) unsigned tag; } PaddingLane;
typedef struct { unsigned char first, second, third; } Odd;

_Static_assert(sizeof(OneGP)==8 && sizeof(OneSSE)==8, "one eightbyte");
_Static_assert(sizeof(TwoGP)==16 && sizeof(TwoSSE)==16, "two eightbytes");
_Static_assert(sizeof(GpSse)==16 && sizeof(SseGp)==16, "mixed");
_Static_assert(sizeof(Memory)==24 && sizeof(Packed)==9, "MEMORY records");
_Static_assert(sizeof(Aligned)==32 && _Alignof(Aligned)==16, "aligned MEMORY record");

_Static_assert(sizeof(PaddingLane)==16 && _Alignof(PaddingLane)==16, "only padding in lane 1");
_Static_assert(sizeof(Odd)==3, "partial INTEGER lane");
enum { ALL_REGS=1, GP_ROLLBACK, SSE_ROLLBACK, MIX_GP_EXHAUSTED,
       MIX_SSE_EXHAUSTED, MEMORY_STACK, ODD_REGISTER, ODD_OVERFLOW };
typedef int (*dispatch)(unsigned mode, ...);
int air_collect(unsigned mode, ...);
int peer_collect(unsigned mode, ...);
int air_send(unsigned mode, dispatch alternate);
int peer_send(unsigned mode, dispatch alternate);
#endif
