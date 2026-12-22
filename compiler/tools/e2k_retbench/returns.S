/* Standalone e2k64 return-link experiment, NOT the production guest ABI.
 * One native activation and fixed WD, no rotation, context or chain access.
 * The timed section uses direct branches/CT, arithmetic and ordinary memory.
 * r0=depth, r1=repetitions, r2=stack end, r3=hash, r4=results,
 * r6=start, r8=guest LR, r9=depth used, r11=FP, r12=SP, r13..14=scratch,
 * r16..19=optional cache. Native ABI return only after measurement.
 *
 * mode 0: baseline [FP, LR] software frame; 1: software link only;
 *      2: statically bounded GPR links; 3: GPR links with spill/refill;
 *      4: v5 QP high + low as a 2-link stack, not a disjoint vector bank.
 *      5: GPR cache, refill predicate produced on the previous return;
 *      6: one-link delay line; unconditional spill of the previous link;
 *      7: full canonical frame, bypass the top FP/LR via two GPRs.
 * A prefetch variant prepares CTPR3 at the caller; only a dynamically
 * reached leaf can still use it. Every other return consumes a saved PC. */
.text
.ignore ld_st_style
.ignore strict_delay

.macro descend pc, cont, next, leaf, code, mode, slots, prefetch
.set .Loffset\@,\cont - \pc
\pc:
{ rrd,0 %ip,%dr14
  cmpedb,1 %dr9,%dr0,%pred0
.if (\mode >= 3) && (\mode <= 5)
  cmpbedb,3 \slots,%dr9,%pred1
.endif
.if \mode == 4
  qpswitchd,4 %qpr16,%qpr13
.endif
  disp %ctpr1,\next
  nop 2 }
{ ibranch \leaf ? %pred0 }
{
.if \prefetch
  disp %ctpr3,\cont
.endif
.if (\mode == 0) || (\mode == 7)
  std,2 %dr12,-16,%dr11
  std,5 %dr12,-8,%dr8
  subd,0 %dr12,16,%dr12
  subd,1 %dr12,16,%dr11
.if \mode == 7
  addd,3 0,%dr8,%dr16
  addd,4 0,%dr11,%dr17
.endif
.elseif \mode == 6
  std,2 %dr12,-8,%dr16
  addd,3 0,%dr8,%dr16
  subd,0 %dr12,8,%dr12
.elseif \mode == 1
  std,2 %dr12,-8,%dr8
  subd,0 %dr12,8,%dr12
.else
.if \mode == 4
  qppackdl,1 %dr16,%dr8,%qpr16
  std,2 %dr12,-8,%dr13 ? %pred1
.else
  addd,3 0,%dr8,%dr16
  addd,4 0,%dr16,%dr17
.if \slots == 4
  addd,0 0,%dr17,%dr18
  addd,1 0,%dr18,%dr19
.endif
.if (\mode == 3) || (\mode == 5)
.if \slots == 4
  std,2 %dr12,-8,%dr19 ? %pred1
.else
  std,2 %dr12,-8,%dr17 ? %pred1
.endif
.endif
.endif
.if \mode >= 3
  subd,5 %dr12,8,%dr12 ? %pred1
.endif
.endif
}
{ addd,0 %dr9,1,%dr9
  addd,1 %dr14,_f32s .Loffset\@,%dr8
  ct %ctpr1 }

\cont:
{ scld,1 %dr3,7,%dr3
  subd,4 %dr9,1,%dr9
.if \mode == 0
  ldd,0 %dr12,8,%dr8
  ldd,2 %dr12,0,%dr11
  addd,3 %dr12,16,%dr12
  nop 2
.elseif \mode == 1
  ldd,0 %dr12,0,%dr8
  addd,3 %dr12,8,%dr12
  nop 2
.else
  movtd,0 %dr16,%ctpr2
.if \mode == 7
  addd,2 0,%dr16,%dr8
  addd,3 0,%dr17,%dr11
  addd,5 %dr12,16,%dr12
.elseif \mode == 6
  ldd,2 %dr12,0,%dr16
  addd,3 0,%dr16,%dr8
  addd,5 %dr12,8,%dr12
.elseif \mode == 5
  addd,3 0,%dr16,%dr8
.elseif \mode >= 3
  cmpbdb,3 \slots,%dr9,%pred1
  nop 1
.endif
.endif
}
{ xord,1 %dr3,\code,%dr3
.if \mode < 2
  movtd,0 %dr8,%ctpr2
.elseif \mode == 7
/* r17 is the caller's FP. At the outermost boundary it must point
 * to a readable 16-byte sentinel, not the null pointer. */
  ldd,0 %dr17,8,%dr16
  ldd,2 %dr17,0,%dr17
.elseif \mode == 5
  addd,0 %dr12,8,%dr12 ? %pred2
  addd,3 0,%dr17,%dr16
.if \slots == 4
  addd,4 0,%dr18,%dr17
  addd,5 0,%dr19,%dr18
  ldd,2 %dr12,0,%dr19 ? %pred2
.else
  ldd,2 %dr12,0,%dr17 ? %pred2
.endif
.elseif \mode < 6
  addd,0 0,%dr16,%dr8
.if \mode == 4
  qpswitchd,3 %qpr16,%qpr16
  ldd,2 %dr12,0,%dr13 ? %pred1
  nop 2
.else
  addd,3 0,%dr17,%dr16
.if \slots == 4
  addd,4 0,%dr18,%dr17
  addd,5 0,%dr19,%dr18
.endif
.if \mode == 3
.if \slots == 4
  ldd,2 %dr12,0,%dr19 ? %pred1
.else
  ldd,2 %dr12,0,%dr17 ? %pred1
.endif
.endif
.endif
.endif
}
{
.if \mode == 5
  cmpbdb,3 \slots,%dr9,%pred2
.elseif (\mode == 3) || (\mode == 4)
  addd,5 %dr12,8,%dr12 ? %pred1
.endif
.if \mode == 4
  qppackdl,1 %dr13,%dr16,%qpr16 ? %pred1
.endif
  ct %ctpr2 }
.endm

/* All indirect destinations are in the first part of their own page,
 * outside the page banks affected by MCSTBug 146897. All store/reload
 * paths have intervening real packets (#123567), never just HS.nop. */
.macro variant name, mode, slots, prefetch
.balign 4096
.global \name
.type \name, #function
\name:
.if \mode == 4
{ setwd wsz=10,nfx=0,dbl=1
  setbp psz=0 }
{ qppackdl,0 0,0,%qpr16
  qppackdl,1 0,0,%qpr13 }
.else
{ setwd wsz=10,nfx=1,dbl=1
  setbp psz=0 }
{ addd,0 0,0,%dr16
  addd,1 0,0,%dr17
  addd,3 0,0,%dr18
  addd,4 0,0,%dr19 }
.endif
{ addd,0 0,0,%dr9
  addd,1 0,%dr2,%dr11
  addd,3 0,%dr2,%dr12
.if \mode == 6
  addd,4 0,%dr2,%dr16
.endif
}
{ rrd,0 %clkr,%dr6 }
.set .Lendoff\@,.Ldone\@ - .Louter\@
.Louter\@:
{ rrd,0 %ip,%dr14
.if \prefetch
  disp %ctpr3,.Ldone\@
.endif
  nop 1 }
{ addd,1 %dr14,_f32s .Lendoff\@,%dr8 }
  descend .La\@,.Lra\@,.Lb\@,.Lleaf\@,3,\mode,\slots,\prefetch
  descend .Lb\@,.Lrb\@,.La\@,.Lleaf\@,5,\mode,\slots,\prefetch
.Lleaf\@:
.if \prefetch
{ addd,1 %dr3,1,%dr3
.if \mode == 5
  cmpbdb,3 \slots,%dr9,%pred2
.endif
  ct %ctpr3 }
.else
{ movtd,0 %dr8,%ctpr2
  addd,1 %dr3,1,%dr3
.if \mode == 5
  cmpbdb,3 \slots,%dr9,%pred2
.endif
}
{ ct %ctpr2 }
.endif
.Ldone\@:
{ cmpedb,0 %dr1,1,%pred7
  subd,1 %dr1,1,%dr1
  nop 2 }
{ ibranch .Louter\@ ? ~%pred7 }
/* CLKR is not a barrier: consume the final result and leave a gap before
 * the second read. Counter stores, native return and C checks are untimed. */
{ addd,0 0,%dr3,%dr0
  nop 3 }
{ rrd,0 %clkr,%dr7
  return %ctpr3
  nop 1 }
{ subd,0 %dr7,%dr6,%dr7
  std,2 %dr4,8,%dr9
  std,5 %dr4,16,%dr12 }
{ std,2 %dr4,0,%dr7
  std,5 %dr4,24,%dr11 }
{ ct %ctpr3 }
.size \name,.-\name
.endm

variant rb_frame,   0,0,0
variant rb_frame_ct,0,0,1
variant rb_link,    1,0,0
variant rb_link_ct, 1,0,1
variant rb_reg2,    2,2,0
variant rb_reg4,    2,4,0
variant rb_cache2,  3,2,0
variant rb_cache4,  3,4,0
variant rb_cache4_ct,3,4,1
#ifdef AIR_E2K_RET_QP
variant rb_qp2,     4,2,0
variant rb_qp2_ct,  4,2,1
#endif

variant rb_reg2_ct,  2,2,1
variant rb_reg4_ct,  2,4,1
variant rb_pipe2,    5,2,0
variant rb_pipe4,    5,4,0
variant rb_pipe4_ct, 5,4,1
variant rb_delay,    6,1,0
variant rb_delay_ct, 6,1,1
variant rb_bypass,   7,1,0
variant rb_bypass_ct,7,1,1

.section .note.GNU-stack,"",@progbits
