.text
.globl dirty_false
.type dirty_false,@function
dirty_false:
    movabs $0x935538a05789ab00, %rax
    ret

.globl dirty_true
.type dirty_true,@function
dirty_true:
    movabs $0x935538a05789ab01, %rax
    ret

.globl check_gpr_bool
.type check_gpr_bool,@function
check_gpr_bool:
    movabs $0x935538a05789ab00, %rdi
    jmp read_bool

.globl check_stack_bool
.type check_stack_bool,@function
check_stack_bool:
    subq $8, %rsp
    movabs $0x935538a05789ab00, %rax
    movq %rax, (%rsp)
    xorl %edi, %edi
    xorl %esi, %esi
    xorl %edx, %edx
    xorl %ecx, %ecx
    xorl %r8d, %r8d
    xorl %r9d, %r9d
    call read_bool7
    addq $8, %rsp
    ret

.section .note.GNU-stack,"",@progbits
