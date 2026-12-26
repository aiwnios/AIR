.text
.globl phases
.type phases,@function
phases:
    pushq %rbp
    movq %rsp,%rbp
    pushq %rbx
    andq $-32,%rsp
    movl $8,%ebx
1:
    /* Call-site RSP 0 mod 32 -> callee entry 24 mod 32. */
    leaq 1000(%rbx),%rdi
    call exercise
    testl %eax,%eax
    jne 2f
    /* Call-site RSP 16 mod 32 -> callee entry 8 mod 32. */
    subq $16,%rsp
    leaq 1001(%rbx),%rdi
    call exercise
    testl %eax,%eax
    jne 3f
    addq $16,%rsp
    decq %rbx
    jnz 1b
    xorl %eax,%eax
    jmp 4f
2:  movl $1,%eax
    jmp 4f
3:  movl $3,%eax
4:  movq -8(%rbp),%rbx
    leave
    ret
.size phases,.-phases
.section .note.GNU-stack,"",@progbits
