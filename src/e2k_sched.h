#pragma once

#include "air/ir.h"
#include "e2k_encode.h"

/* Schedule one straight-line region, ending at most in one transfer.
 * Unknown/opaque operations, labels, call continuations, fences and
 * setwd/setbn are region boundaries; never reorder through them.
 * Inline assembly (nasms) and pinned physical registers (npins) are opaque
 * barriers checked via air_can_schedule(f): when !air_can_schedule(f), the
 * scheduler preserves strict in-order issue across the region.
 * %b[k] uses the fixed guest mapping %r[64+k] (rbs=32, rcur=0). */
typedef enum {
  AIR_E2K_ALS = 0,          /* op/dst/src1/src2 as for air_e2k_add */
  AIR_E2K_PREP_DISP,        /* dst = CTPR, src2.value = relative byte delta */
  AIR_E2K_PREP_MOVTD,       /* dst = CTPR, src2 = target; ALC0 only */
  AIR_E2K_PREP_RETURN,      /* CTPR3 */
  AIR_E2K_PLS_LANDP,        /* dst = pred, src1 = pred(p0,neg0), src2.value = pred(p1,neg1) */
  AIR_E2K_PLS_LANDP3,       /* dst = pred, src1 = c0|(c1<<8), src2.value = c2 (PLS0+PLS1) */
  AIR_E2K_PLS_LANDP4,       /* dst = pred, src1 = c0|(c1<<8), src2.value = c2|(c3<<8) (PLS0..2) */
  AIR_E2K_MOVA,             /* dst = reg, src1 = (fmt<<12)|(area<<6)|(ind<<1)|am, src2.value = half(0/1) */
  AIR_E2K_CT,               /* dst = CTPR, must be the final input */
  AIR_E2K_CT_LOOP,          /* dst = CTPR, src1 = alcf(0/1), ? %NOT_LOOP_END; alc alct=1 */
  AIR_E2K_IBRANCH,          /* src2.value = byte delta, must be final */
  AIR_E2K_CMP_IBRANCH       /* op=int cmp, dst=pred, src1/src2=args, condition=inv(0/1), type-9 */
} AirE2kControl;

enum {
  AIR_E2K_SCHED_LOOP_MODE = 1u << 31 /* Stamp HS.loop_mode=1 on every emitted packet. */
};

typedef struct {
  AirE2kOpcode op;
  unsigned dst, src1;
  AirE2kOperand src2;
  unsigned condition;       /* zero, AIR_E2K_ALWAYS or air_e2k_pred() */
  unsigned memory;          /* 0: ordinary; other: proven private memory partition */
  AirE2kControl control;
  unsigned channels;        /* zero: all legal; otherwise narrow ALC mask */
  uint8_t speculative;      /* non-zero: emit ALS speculative mode (,sm) */
  uint8_t mas;              /* optional 7-bit CS1 MAS (e.g. DAM lock 0x4, check 0x3) */
  uint8_t ipd;              /* PREP_DISP/MOVTD: 0=default(no SS), 1..4=explicit ipd (ipd-1) */
  uint8_t volatile_memory;  /* Source observable, never predicate/speculate. */
#if AIR_EXPERIMENTAL_E2K_UNROLL
  unsigned ordered_memory;  /* Preserve plain memory issue order in a cloned loop. */
#endif
} AirE2kInsn;

typedef struct {
  AirE2kBundle bundle;
  unsigned cycle;
  /* AIR_E2K_NO_OP if empty. CS0 prep and SS transfer may coexist. */
  unsigned channel_to_op[6], prep, transfer;
} AirE2kPacket;

#define AIR_E2K_NO_OP UINT32_MAX

typedef struct {
  AirE2kPacket *packets;
  unsigned count, cycles;
} AirE2kSchedule;

/* iset = 3..6; timing classes are conservative estimates, not CPU detection.
 * Output must be zeroed or disposed. GETSP needs its own region.
 * RRD_IP may share with independent work; bind its PC and literal to
 * their actual packed locations, not the pre-schedule offsets. */
int air_e2k_schedule(const AirE2kInsn *insn, unsigned n, unsigned iset,
                      AirE2kSchedule *out);
int air_e2k_schedule_ex(const AirE2kInsn *insn, unsigned n, unsigned iset,
                        unsigned opt_flags, AirE2kSchedule *out);
int air_e2k_schedule_fn(const AirFunction *f, const AirE2kInsn *insn, unsigned n,
                        unsigned iset, unsigned opt_flags, AirE2kSchedule *out);
void air_e2k_schedule_dispose(AirE2kSchedule *s);
