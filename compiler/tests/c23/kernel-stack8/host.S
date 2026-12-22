.text
.globl invoke
.type invoke,@function
invoke:
    push %rbp
    mov %rsp,%rbp
    test %edi,%edi
    jz 1f
    sub $8,%rsp
1:
    push $9
    push $7
    mov $1,%edi
    mov $2,%esi
    mov $3,%edx
    mov $4,%ecx
    mov $5,%r8d
    mov $6,%r9d
    call bridge
    leave
    ret
.globl host_probe
.type host_probe,@function
host_probe:
    mov %rsp,%rax
    and $15,%eax
    cmp $8,%eax
    jne 2f
    cmpq $7,8(%rsp)
    jne 2f
    cmpq $77,24(%rsp)
    jne 2f
    cmpq $88,32(%rsp)
    jne 2f
    cmpq $9,40(%rsp)
    jne 2f
    mov $9,%eax
    ret
2:
    mov $200,%eax
    ret
.section .note.GNU-stack,"",@progbits
