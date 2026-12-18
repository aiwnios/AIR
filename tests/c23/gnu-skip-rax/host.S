.text
.globl outside
.type outside,@function
outside:
    test %al,%al
    jne 1f
    cmp $1,%edi
    jne 1f
    cmp $2,%esi
    jne 1f
    mov $71,%eax
    ret
1:  mov $200,%eax
    ret
.section .note.GNU-stack,"",@progbits
