/* Native timing wrapper only. CLKR is not serializing. Read the observed
 * result, then leave three cycles before reading the clock. A paired
 * slope removes the fixed cost of both native calls and guest entry. */
.text
.ignore strict_delay
.balign 16
.global rb_ticks
.type rb_ticks, #function
rb_ticks:
{ setwd wsz=4,nfx=1,dbl=1
  return %ctpr3
  addd,0 1,%dr0,%dr1
  nop 3 }
{ rrd,0 %clkr,%dr0
  nop 1 }
{ ct %ctpr3 }
.size rb_ticks,.-rb_ticks
.section .note.GNU-stack,"",@progbits
