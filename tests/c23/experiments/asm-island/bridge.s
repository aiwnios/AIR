# An isolated assembly layout and ABI model, not production lowering.
.text
.globl native_bridge, native_no_bridge
.type native_bridge,@function
native_bridge:
    pushq %rbp
    movq %rsp, %rbp
    subq $32, %rsp
    movq %rdi, -8(%rbp)
    movq %rsi, %r10           # wrong address if the raw jump skips C setup
.Lproducer:
    leal 27(%rdx), %eax       # authored input -> authored output
    .byte 0xe9                # exactly five bytes, across any placement
    .long .Lcapture - . - 4
    .fill MODEL_PADDING, 1, 0x90
.Lcapture:
    movl %eax, -12(%rbp)      # explicit raw live-out captured before setup
.Lsetup:
    xorl %eax, %eax           # stand-in for ordinary AIR temporary use
    movq -8(%rbp), %r10       # stand-in for the other fragment's memory pin
    movl -12(%rbp), %eax      # authored live-in restored after C setup
.Lconsumer:
    movl %eax, (%r10)
    leave
    ret
.size native_bridge,.-native_bridge

.type native_no_bridge,@function
native_no_bridge:
    pushq %rbp
    movq %rsp, %rbp
    subq $32, %rsp
    movq %rdi, -8(%rbp)
    movq %rsi, %r10
    leal 27(%rdx), %eax
    .byte 0xe9
    .long .Lbad_consumer - . - 4
    .fill MODEL_PADDING, 1, 0x90
    xorl %eax, %eax
    movq -8(%rbp), %r10
.Lbad_consumer:
    movl %eax, (%r10)
    leave
    ret
.size native_no_bridge,.-native_no_bridge

.section .rodata,"a"
.globl native_span
.type native_span,@object
native_span:
    .long .Lconsumer - .Lproducer
.size native_span,4
.section .note.GNU-stack,"",@progbits
