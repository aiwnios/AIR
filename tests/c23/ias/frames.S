.text
.globl gated_frame
.type gated_frame,@function
gated_frame:
.cfi_startproc
    pushq %rbp
    .cfi_def_cfa_offset 16
    .cfi_offset %rbp, -16
    movq %rsp,%rbp
    .cfi_def_cfa_register %rbp
    movl $137,%eax
    popq %rbp
    .cfi_def_cfa %rsp,8
    ret
.cfi_endproc
.size gated_frame,.-gated_frame
.section .note.GNU-stack,"",@progbits
