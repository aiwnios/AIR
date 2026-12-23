	.text
	.globl _start
_start:
	brasl	%r14, main
	lghi	%r1, 1		/* exit */
	svc	0
