/* Freestanding e2k64 Linux ABI probe. Link directly with e2k_gateway.S.
 * This intentionally has no libc, TLS setup or dependency on an e2k C
 * compiler. Exit 0 = success; a nonzero exit is the failed check below. */
#define AIR_E2K_ASM 1
#include "e2k_bridge.h"

.text
.ignore ld_st_style
.ignore strict_delay
.balign 4096
.global _start
.type _start, #function
.macro check reg, expected, code
{ cmpedb,0 \reg,\expected,%pred15
  addd,1 0,\code,%dr7 }
{ ibranch .Lexit ? ~%pred15 }
.endm

/* Behave like an eight-slot native caller, with sentinel values in the
 * static-chain and Linux TLS registers. Here only: no libc/thread state. */
_start:
{ setwd wsz=8,nfx=1,dbl=0
  getsp,0 -64,%dr6
  disp %ctpr1,air_e2k_gateway
  addd,1 0,71,%dg12
  addd,3 0,72,%dg13 }
{ addd,0 0,_f64 .Lentry,%dr8 }
{ call %ctpr1,wbs=4 }
check %dr8, 201, 1
check %dg12, 71, 2
check %dg13, 72, 3
{ getsp,0 0,%dr5 }
{ cmpedb,0 %dr5,%dr6,%pred15
  addd,1 0,4,%dr7 }
{ ibranch .Lexit ? ~%pred15 }
{ addd,0 0,0,%dr7 }
.Lexit:
{ setwd wsz=8,nfx=1,dbl=0
  sdisp %ctpr1,3
  addd,0 0,1,%dr8
  addd,1 0,%dr7,%dr9 }
{ call %ctpr1,wbs=4 }

.Louter:
{ setwd wsz=50,nfx=1,dbl=0
  setbn rbs=32,rsz=17,rcur=0
  std,2 %dr12,-16,%dr11
  std,5 %dr12,-8,%dr8
  subd,0 %dr12,16,%dr11
  subd,1 %dr12,48,%dr12 }
{ ldd,0 %dr9,0,%dr13
  ldd,2 %dr9,8,%dr14
  addd,3 %dr0,%dr1,%db[35] }
check %dr13, 9, 5
check %dr14, 10, 6
check %db[35], 3, 7
check %dg16, 51, 8
check %dg17, 52, 9
{ disp %ctpr1,air_e2k_guest_bp
  addd,0 0,_f64 .Lafter_bp,%dr8 }
{ ct %ctpr1 }
.Lafter_bp:
check %dr0, %dr11, 10
{ disp %ctpr1,air_e2k_guest_call_args
  addd,0 0,_f64 .Lsum,%dr0
  addd,1 0,10,%dr1 }
{ addd,0 0,_f64 .Largs,%dr2
  addd,1 0,_f64 .Lsum_ret,%dr8 }
{ ct %ctpr1 }

.Lsum:
{ setwd wsz=8,nfx=1,dbl=0
  addd,0 %dr0,%dr1,%dr0
  addd,1 %dr2,%dr3,%dr2
  addd,3 %dr4,%dr5,%dr4
  addd,4 %dr6,%dr7,%dr6
  ldd,2 %dr9,0,%dr13
  ldd,5 %dr9,8,%dr14 }
{ movtd,0 %dr8,%ctpr1
  addd,1 %dr0,%dr2,%dr0
  addd,3 %dr4,%dr6,%dr4 }
{ addd,0 %dr13,%dr14,%dr13
  addd,1 %dr0,%dr4,%dr0 }
{ addd,0 %dr0,%dr13,%dr0
  ct %ctpr1 }
.Lsum_ret:
check %dr0, 55, 11
{ disp %ctpr1,air_e2k_guest_call_args
  addd,0 0,_f64 .Lnullary,%dr0
  addd,1 0,0,%dr1
  addd,3 0,0,%dr2 }
{ addd,0 0,_f64 .Lnullary_ret,%dr8 }
{ ct %ctpr1 }
.Lnullary:
{ movtd,0 %dr8,%ctpr1
  addd,1 0,42,%dr0 }
{ ct %ctpr1 }
.Lnullary_ret:
check %dr0, 42, 12
{ setwd wsz=50,nfx=1,dbl=0
  disp %ctpr1,air_e2k_native_call
  addd,0 0,_f64 .Lhost,%dr13
  addd,1 0,40,%dr16
  addd,3 0,2,%dr23 }
{ addd,0 0,_f64 .Lhost_ret,%dr8 }
{ ct %ctpr1 }
.Lhost:
{ setwd wsz=4,nfx=1,dbl=0
  getsp,0 0,%dr2
  addd,1 0,_f64 .Lthread,%dr1
  addd,3 0,61,%dr3
  addd,4 0,62,%dr4 }
{ std,2 %dr2,0,%dr0
  std,5 %dr2,56,%dr7
  addd,0 %dr0,%dr7,%dr0
  return %ctpr3 }
{ std,2 %dr1,AIR_E2K_T_FS,%dr3
  std,5 %dr1,AIR_E2K_T_GS,%dr4
  addd,0 0,0,%dg16
  addd,1 0,0,%dg17 }
{ ct %ctpr3 }
.Lhost_ret:
check %dr0, 42, 13
check %dg16, 61, 14
check %dg17, 62, 15

/* First test a local restore, then a callback that must return through
 * its native caller before the parent guest can resume. */
{ disp %ctpr1,air_e2k_guest_setjmp
  addd,0 0,_f64 .Lpad,%dr0
  addd,1 0,_f64 .Lsaved,%dr8 }
{ ct %ctpr1 }
.Lsaved:
{ cmpedb,0 %dr0,1,%pred0 }
{ ibranch .Lrestored ? %pred0 }
check %dr0, 0, 16
{ disp %ctpr1,air_e2k_guest_longjmp
  addd,0 0,_f64 .Lpad,%dr0
  addd,1 0,0,%dr11
  addd,3 0,0,%dr12 }
{ ct %ctpr1 }
.Lrestored:
{ addd,0 0,_f64 .Lstack_end-16,%dr1
  addd,1 0,_f64 .Lstack_end-48,%dr2 }
check %dr11, %dr1, 17
check %dr12, %dr2, 18
{ disp %ctpr1,air_e2k_guest_setjmp
  addd,0 0,_f64 .Lpad,%dr0
  addd,1 0,_f64 .Lcallback_saved,%dr8 }
{ ct %ctpr1 }
.Lcallback_saved:
{ cmpedb,0 %dr0,1,%pred0 }
{ ibranch .Lcallback_restored ? %pred0 }
check %dr0, 0, 19
{ setwd wsz=12,nfx=1,dbl=0
  disp %ctpr1,air_e2k_native_call
  addd,0 0,_f64 .Lhost_callback,%dr13 }
{ addd,1 0,_f64 .Lbad_ret,%dr8 }
{ ct %ctpr1 }
.Lbad_ret:
{ ibranch .Lexit
  addd,0 0,20,%dr7 }

.Lhost_callback:
{ setwd wsz=8,nfx=1,dbl=0
  getsp,0 -64,%dr4
  disp %ctpr1,air_e2k_gateway
  addd,1 0,_f64 .Lcallback_entry,%dr8
  addd,3 0,11,%dg16
  addd,4 0,12,%dg17 }
{ call %ctpr1,wbs=4 }
check %dr8, 0, 21
{ addd,0 0,_f64 .Lthread,%dr2
  addd,1 0,81,%dr3 }
{ ldd,0 %dr2,AIR_E2K_T_PENDING,%dr4
  addd,1 0,_f64 .Lcallback_saved,%dr5 }
check %dr4, %dr5, 22
{ std,2 %dr2,AIR_E2K_T_FS,%dr3
  return %ctpr3
  addd,0 0,3,%dr0 }
{ ct %ctpr3 }

.Lcallback:
check %dg16, 61, 23
check %dg17, 62, 24
{ disp %ctpr1,air_e2k_guest_longjmp
  addd,0 0,_f64 .Lpad,%dr0 }
{ ct %ctpr1 }
.Lcallback_restored:
check %dg16, 81, 25
check %dg17, 62, 26
{ addd,0 0,_f64 .Lthread,%dr2 }
{ ldd,0 %dr2,AIR_E2K_T_PENDING,%dr4 }
check %dr4, 0, 27
{ disp %ctpr1,air_e2k_guest_longjmp
  addd,0 0,_f64 .Lfresh,%dr0 }
{ ct %ctpr1 }
.Lfresh_start:
check %dr11, 0, 28
{ addd,0 0,_f64 .Lother_end,%dr2 }
check %dr12, %dr2, 29
{ movtd,0 %dr8,%ctpr1
  addd,1 0,201,%dr0 }
{ ct %ctpr1 }

.data
.balign 16
.Lentry:
.quad .Lthread,1,air_e2k_guest_leave,.Louter,.Lstack_end,0,.Largs+64,0
.quad 1,2,3,4,5,6,7,8,.Lstack_end
.Largs:
.quad 1,2,3,4,5,6,7,8,9,10
.Lcallback_entry:
.quad .Lthread,2,air_e2k_guest_leave,.Lcallback,.Lother_end,0,0,.Lentry
.zero 64
.quad .Lother_end
.Lthread:
.quad 51,52,0,0,0,0,0,.Lentry
.zero 40
#if AIR_E2K_PROFILE
.zero 56 /* absent sampling hook and six direct counters */
#endif
.Lpad:
.zero 40
.Lfresh:
.quad .Lfresh_start,.Lother_end,0,0,.Lother_end
.bss
.balign 16
.zero 4096
.Lstack_end:
.zero 4096
.Lother_end:
.section .note.GNU-stack,"",@progbits
