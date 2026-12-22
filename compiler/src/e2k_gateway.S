/* e2k64 Linux, unprotected ABI. All entries except air_e2k_gateway are
 * jump targets inside *the same native window*, not host functions.
 * The incoming native caller gives us 4 register pairs. We reserve one
 * 64-byte outgoing home area for this activation, not per guest call.
 * The caller's USD and window are restored by the one native return. */
#define AIR_E2K_ASM 1
#include "e2k_bridge.h"

.text
.ignore ld_st_style
.ignore strict_delay

#if AIR_E2K_PROFILE
/* The owner is the only writer. These sites do not consume guest r5/r6.
 * Leave a packet between the load and store, including on v3 machines. */
.macro profile_count offset
{ ldd,0 %dr10,AIR_E2K_E_THREAD,%dr6 }
{ ldd,0 %dr6,\offset,%dr5 }
{ addd,0 %dr5,1,%dr5 }
{ std,2 %dr6,\offset,%dr5 }
.endm
#endif

/* Keep this small group of indirect targets and the instruction after the
 * C call away from the vulnerable end-of-page banks (MCSTBug 146897). */
.balign 4096
.global air_e2k_gateway
.type air_e2k_gateway, #function
air_e2k_gateway:
{ setwd wsz=12,nfx=1,dbl=0
  setbp psz=0
  getsp,0 -64,%dr15
  addd,1 0,%dr0,%dr10
  ldd,2 %dr0,AIR_E2K_E_PC,%dr13
  ldd,3 %dr0,AIR_E2K_E_THREAD,%dr14 }
{ ldd,0 %dr10,AIR_E2K_E_SP,%dr12
  ldd,2 %dr10,AIR_E2K_E_FP,%dr11
  ldd,3 %dr10,AIR_E2K_E_LEAVE,%dr8
  ldd,5 %dr10,AIR_E2K_E_TAIL,%dr9 }
{ ldd,0 %dr10,AIR_E2K_E_WORDS,%dr0
  ldd,2 %dr10,AIR_E2K_E_WORDS+8,%dr1
  ldd,3 %dr10,AIR_E2K_E_WORDS+16,%dr2
  ldd,5 %dr10,AIR_E2K_E_WORDS+24,%dr3 }
{ movtd,0 %dr13,%ctpr1
#if AIR_E2K_LINK_BYPASS
  cmpedb,1 0,1,%pred31
#endif
  ldd,2 %dr14,AIR_E2K_T_FS,%dg16
  ldd,3 %dr14,AIR_E2K_T_GS,%dg17 }
{ ldd,0 %dr10,AIR_E2K_E_WORDS+32,%dr4
  ldd,2 %dr10,AIR_E2K_E_WORDS+40,%dr5
  ldd,3 %dr10,AIR_E2K_E_WORDS+48,%dr6
  ldd,5 %dr10,AIR_E2K_E_WORDS+56,%dr7 }
{ ct %ctpr1 }

.global air_e2k_guest_leave
air_e2k_guest_leave:
{ return %ctpr3 }
{ ct %ctpr3 }

/* r13 = native function, r16..23 = up to eight scalar argument words.
 * Shrink after spills, before the hardware call. Only r0..15 are ours
 * across that call; r16 begins the four pairs inherited by the callee.
 * The guest's continuation, SP and FP are visible to nested callbacks.
 * A native call invalidates all CTPRs and may destroy both TLS globals. */
.global air_e2k_native_call
air_e2k_native_call:
{ addd,0 0,0,%dr15 }
/* Generated import thunks also pass ret_void in r15. Don't consume
 * r16 after a void native call: it can carry a diagnostic tag. */
.global air_e2k_native_thunk
air_e2k_native_thunk:
{ setwd wsz=12,nfx=1,dbl=0
#if !AIR_E2K_PROFILE
  movtd,0 %dr13,%ctpr1
#endif
  cmpedb,1 %dr15,0,%pred1
  addd,3 0,0,%dr0
  std,2 %dr10,AIR_E2K_E_PC,%dr8
  std,5 %dr10,AIR_E2K_E_SP,%dr12 }
{ ldd,0 %dr10,AIR_E2K_E_THREAD,%dr14
  std,2 %dr10,AIR_E2K_E_FP,%dr11 }
{ std,2 %dr10,AIR_E2K_E_SAVED_G,%dg26
  std,5 %dr10,AIR_E2K_E_SAVED_G+8,%dg27 }
{ std,2 %dr10,AIR_E2K_E_SAVED_G+16,%dg28
  std,5 %dr10,AIR_E2K_E_SAVED_G+24,%dg29 }
{ std,2 %dr10,AIR_E2K_E_SAVED_G+32,%dg30
  std,5 %dr10,AIR_E2K_E_SAVED_G+40,%dg31 }
#if AIR_E2K_PROFILE
/* Before the import, preserve its arguments below WBS=12. Sampling on
 * return would miss non-returning imports and could read a retired stack.
 * The bare assembler test has no C helper and passes a null hook. */
{ setwd wsz=16,nfx=1,dbl=0
  ldd,0 %dr14,AIR_E2K_T_SAMPLE,%dr2 }
{ cmpedb,0 %dr2,0,%pred0 }
{ ibranch .Lsample_done ? %pred0 }
{ movtd,0 %dr2,%ctpr2
  addd,1 0,%dr10,%dr24 }
{ call %ctpr2,wbs=12 }
.Lsample_done:
{ setwd wsz=12,nfx=1,dbl=0
  movtd,0 %dr13,%ctpr1
  cmpedb,1 %dr15,0,%pred1
  addd,3 0,0,%dr0 }
#endif
{ call %ctpr1,wbs=8 }
{ movtd,1 %dr16,%dr0 ? %pred1
  ldd,0 %dr14,AIR_E2K_T_EVENTS,%dr1
  ldd,2 %dr14,AIR_E2K_T_PENDING,%dr13
#if AIR_E2K_LINK_BYPASS
  cmpedb,4 0,0,%pred31
#endif
  ldd,3 %dr14,AIR_E2K_T_FS,%dg16
  ldd,5 %dr14,AIR_E2K_T_GS,%dg17 }
{ ldd,0 %dr10,AIR_E2K_E_SAVED_G,%dg26
  ldd,2 %dr10,AIR_E2K_E_SAVED_G+8,%dg27
  ldd,3 %dr10,AIR_E2K_E_SAVED_G+16,%dg28
  ldd,5 %dr10,AIR_E2K_E_SAVED_G+24,%dg29 }
{ movtd,0 %dr8,%ctpr1
  addd,1 %dr14,AIR_E2K_T_PENDING,%dr15
  ldd,2 %dr14,AIR_E2K_T_STOP,%dr2
  ldd,3 %dr10,AIR_E2K_E_SAVED_G+32,%dg30
  ldd,5 %dr10,AIR_E2K_E_SAVED_G+40,%dg31 }
{ cmpedb,0 %dr13,0,%pred0
  ord,1 %dr1,%dr2,%dr3 }
{ cmpedb,0 %dr3,0,%pred2
  ibranch .Lresume ? ~%pred0 }
{ ct %ctpr1 ? %pred2 }

/* Safepoint on native return. The aligned event load is only a hint;
 * the owning host hook consumes the bits with an acquire exchange.
 * The hook may re-enter the guest. Keep the original result in r0
 * below WBS, and never invoke the poller recursively. STOP propagates
 * out one native frame at a time, without pthread_exit's forced unwind. */
{ cmpedb,0 %dr2,0,%pred3
  ldd,2 %dr14,AIR_E2K_T_POLL,%dr3
  ldd,3 %dr14,AIR_E2K_T_POLLING,%dr4 }
{ ibranch .Lstop ? ~%pred3 }
{ cmpedb,0 %dr3,0,%pred4
  cmpedb,1 %dr4,0,%pred5 }
{ ct %ctpr1 ? %pred4 }
{ ct %ctpr1 ? ~%pred5 }
{ movtd,0 %dr3,%ctpr2
  addd,1 0,1,%dr1
  addd,3 0,%dr10,%dr16 }
{ std,2 %dr14,AIR_E2K_T_POLLING,%dr1 }
#if AIR_E2K_PROFILE
profile_count AIR_E2K_T_POLLS
#endif
{ call %ctpr2,wbs=8 }
{ movtd,0 %dr8,%ctpr1
  addd,1 0,0,%dr1
  ldd,2 %dr14,AIR_E2K_T_PENDING,%dr13
#if AIR_E2K_LINK_BYPASS
  cmpedb,4 0,0,%pred31
#endif
  ldd,3 %dr14,AIR_E2K_T_FS,%dg16
  ldd,5 %dr14,AIR_E2K_T_GS,%dg17 }
{ ldd,0 %dr10,AIR_E2K_E_SAVED_G,%dg26
  ldd,2 %dr10,AIR_E2K_E_SAVED_G+8,%dg27
  ldd,3 %dr10,AIR_E2K_E_SAVED_G+16,%dg28
  ldd,5 %dr10,AIR_E2K_E_SAVED_G+24,%dg29 }
{ ldd,0 %dr10,AIR_E2K_E_SAVED_G+32,%dg30
  ldd,3 %dr10,AIR_E2K_E_SAVED_G+40,%dg31 }
{ ldd,0 %dr14,AIR_E2K_T_STOP,%dr2
  std,2 %dr14,AIR_E2K_T_POLLING,%dr1 }
{ cmpedb,0 %dr13,0,%pred0
  cmpedb,1 %dr2,0,%pred2 }
{ ibranch .Lresume ? ~%pred0 }
{ ct %ctpr1 ? %pred2 }
.Lstop:
#if AIR_E2K_PROFILE
profile_count AIR_E2K_T_STOPS
#endif
{ return %ctpr3
  addd,0 0,0,%dr0 }
{ ct %ctpr3 }

/* With caller saves placed by the compiler, the only non-volatile guest
 * state is the continuation PC, SP and FP. No setjmp, getcontext, or
 * chain-stack access occurs here. SetJmp returns 0, LongJmp resumes at 1. */
/* The task pad is separate from the by-value exception pad. Preserve
 * the thread's durable owner ID and the selected HolyC task (Fs), then
 * save the same jump-only continuation as an ordinary SetJmp. */
.global air_e2k_guest_task_save
air_e2k_guest_task_save:
#if AIR_E2K_PROFILE
profile_count AIR_E2K_T_TASK_SAVES
#endif
{ ldd,0 %dr10,AIR_E2K_E_THREAD,%dr2
  std,2 %dr0,AIR_E2K_TASK_FS,%dg16 }
{ ldd,0 %dr2,AIR_E2K_T_OWNER,%dr3 }
{ std,2 %dr0,AIR_E2K_TASK_OWNER,%dr3 }
.global air_e2k_guest_setjmp
air_e2k_guest_setjmp:
#if AIR_E2K_PROFILE
profile_count AIR_E2K_T_SAVES
#endif
{ movtd,0 %dr8,%ctpr1
  ldd,2 %dr10,AIR_E2K_E_STACK_HI,%dr14
  ldd,3 %dr10,AIR_E2K_E_SCOPE,%dr13
  std,5 %dr0,AIR_E2K_C_PC,%dr8 }
{ std,2 %dr0,AIR_E2K_C_SP,%dr12
  std,5 %dr0,AIR_E2K_C_FP,%dr11 }
{ std,2 %dr0,AIR_E2K_C_G26,%dg26
  std,5 %dr0,AIR_E2K_C_G26+8,%dg27 }
{ std,2 %dr0,AIR_E2K_C_G26+16,%dg28
  std,5 %dr0,AIR_E2K_C_G26+24,%dg29 }
{ std,2 %dr0,AIR_E2K_C_G26+32,%dg30
  std,5 %dr0,AIR_E2K_C_G26+40,%dg31 }
{ std,2 %dr0,AIR_E2K_C_SCOPE,%dr13
  std,5 %dr0,AIR_E2K_C_STACK_HI,%dr14
  addd,0 0,0,%dr0
  ct %ctpr1 }

.global air_e2k_guest_longjmp
air_e2k_guest_longjmp:
#if AIR_E2K_PROFILE
profile_count AIR_E2K_T_JUMPS
#endif
{ ldd,0 %dr10,AIR_E2K_E_THREAD,%dr14
  addd,1 0,%dr0,%dr15 }
.Lresume:
#if AIR_E2K_PROFILE
profile_count AIR_E2K_T_TRANSFERS
#endif
{ ldd,0 %dr15,AIR_E2K_C_PC,%dr13
  ldd,2 %dr15,AIR_E2K_C_SP,%dr12
  ldd,3 %dr15,AIR_E2K_C_FP,%dr11
  ldd,5 %dr15,AIR_E2K_C_SCOPE,%dr1 }
{ ldd,0 %dr10,AIR_E2K_E_SCOPE,%dr3
  ldd,2 %dr10,AIR_E2K_E_LEAVE,%dr8
  ldd,3 %dr14,AIR_E2K_T_FS,%dg16
  ldd,5 %dr14,AIR_E2K_T_GS,%dg17 }
{ ldd,0 %dr15,AIR_E2K_C_G26,%dg26
  ldd,2 %dr15,AIR_E2K_C_G26+8,%dg27
  ldd,3 %dr15,AIR_E2K_C_G26+16,%dg28
  ldd,5 %dr15,AIR_E2K_C_G26+24,%dg29 }
{ movtd,0 %dr13,%ctpr1
  cmpedb,1 %dr1,0,%pred0
  ldd,2 %dr15,AIR_E2K_C_STACK_HI,%dr4
  ldd,3 %dr15,AIR_E2K_C_G26+32,%dg30
  ldd,5 %dr15,AIR_E2K_C_G26+40,%dg31
  addd,4 0,1,%dr0 }
{ addd,0 0,0,%dr2
  cmpedb,1 %dr1,%dr3,%pred1
#if AIR_E2K_LINK_BYPASS
  cmpedb,4 %dr1,%dr3,%pred31
#endif
  std,2 %dr10,AIR_E2K_E_STACK_HI,%dr4 ? %pred0
  ct %ctpr1 ? %pred0 }
{ std,2 %dr14,AIR_E2K_T_PENDING,%dr2 ? %pred1
  std,5 %dr10,AIR_E2K_E_STACK_HI,%dr4 ? %pred1
  ct %ctpr1 ? %pred1 }

/* A callback is returning to a scope outside this native activation.
 * Copy the pad before it goes out of scope. Never jump past the native
 * caller: return to it normally and let its gate consume the pending
 * transfer. C checks that the target belongs to a still-live ancestor. */
{ std,2 %dr14,AIR_E2K_T_PENDING+8,%dr12
  std,5 %dr14,AIR_E2K_T_PENDING+16,%dr11
  return %ctpr3 }
{ std,2 %dr14,AIR_E2K_T_PENDING+24,%dr1
  std,5 %dr14,AIR_E2K_T_PENDING,%dr13
  addd,0 0,0,%dr0 }
{ std,2 %dr14,AIR_E2K_T_PENDING+AIR_E2K_C_G26,%dg26
  std,5 %dr14,AIR_E2K_T_PENDING+AIR_E2K_C_G26+8,%dg27 }
{ std,2 %dr14,AIR_E2K_T_PENDING+AIR_E2K_C_G26+16,%dg28
  std,5 %dr14,AIR_E2K_T_PENDING+AIR_E2K_C_G26+24,%dg29 }
{ std,2 %dr14,AIR_E2K_T_PENDING+AIR_E2K_C_G26+32,%dg30
  std,5 %dr14,AIR_E2K_T_PENDING+AIR_E2K_C_G26+40,%dg31 }
{ std,2 %dr14,AIR_E2K_T_PENDING+32,%dr4
  ct %ctpr3 }

/* Dynamic guest-to-guest Call and CallArgs are tail transfers: keep r8
 * and the existing stack. Never read a non-existent argv element, and return
 * 0 cleanly on a NULL target rather than branching to 0x0. */
.global air_e2k_guest_call
air_e2k_guest_call:
{ cmpedb,0 %dr0,0,%pred0 }
{ ibranch air_e2k_guest_zero ? %pred0 }
{ movtd,0 %dr0,%ctpr1 }
{ ct %ctpr1 }

.global air_e2k_guest_call_args
air_e2k_guest_call_args:
{ cmpedb,0 %dr0,0,%pred0 }
{ ibranch air_e2k_guest_zero ? %pred0 }
{ movtd,0 %dr0,%ctpr1
  addd,1 0,%dr2,%dr13
  addd,3 0,0,%dr9
  cmpldb,4 8,%dr1,%pred8 }
{ cmpldb,0 0,%dr1,%pred0
  cmpldb,1 1,%dr1,%pred1
  cmpldb,3 2,%dr1,%pred2
  cmpldb,4 3,%dr1,%pred3 }
{ cmpldb,0 4,%dr1,%pred4
  cmpldb,1 5,%dr1,%pred5
  cmpldb,3 6,%dr1,%pred6
  cmpldb,4 7,%dr1,%pred7 }
{ ldd,0 %dr13,0,%dr0 ? %pred0
  ldd,2 %dr13,8,%dr1 ? %pred1
  ldd,3 %dr13,16,%dr2 ? %pred2
  ldd,5 %dr13,24,%dr3 ? %pred3
  addd,1 %dr13,64,%dr9 ? %pred8 }
{ ldd,0 %dr13,32,%dr4 ? %pred4
  ldd,2 %dr13,40,%dr5 ? %pred5
  ldd,3 %dr13,48,%dr6 ? %pred6
  ldd,5 %dr13,56,%dr7 ? %pred7 }
{ ct %ctpr1 }

.global air_e2k_guest_bp
air_e2k_guest_bp:
{ movtd,0 %dr8,%ctpr1
  addd,1 0,%dr11,%dr0 }
{ ct %ctpr1 }

.global air_e2k_guest_zero
air_e2k_guest_zero:
{ movtd,0 %dr8,%ctpr1
  addd,1 0,0,%dr0 }
{ ct %ctpr1 }

.size air_e2k_gateway, .-air_e2k_gateway
.section .note.GNU-stack,"",@progbits
