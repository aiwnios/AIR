.text
.globl entry
.type entry,@function
entry:
    leaq 8(%rsp),%r10
    testq $63,%r10
    jne 1f
    cmpq $7,(%r10)
    jne 1f
    cmpq $10,32(%r10)
    jne 1f
    cmpq $41,64(%r10)
    jne 1f
    cmpq $20,128(%r10)
    jne 1f
    cmpq $55,192(%r10)
    jne 1f
    jmp call_body
1:  movl $9,%eax
    ret
.size entry,.-entry

/* Exercise every incoming 16-byte residue modulo 128. No caller promises
 * stronger alignment when invoking exercise(W). It does need a stronger
 * stack internally for its own calls, even with live VLAs. */
.globl phases
.type phases,@function
phases:
    pushq %rbp
    movq %rsp,%rbp
    andq $-128,%rsp
    movl $8,%edi
    subq $16,%rsp
1:  movq %rdi,(%rsp)
    call exercise
    testl %eax,%eax
    jne 2f
    movq (%rsp),%rdi
    subq $16,%rsp
    decq %rdi
    jnz 1b
2:  leave
    ret
.size phases,.-phases
.section .note.GNU-stack,"",@progbits
