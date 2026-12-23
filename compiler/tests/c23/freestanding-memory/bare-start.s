.text
.globl _start
.type _start,@function
_start:
  andq $-16,%rsp
  subq $16,%rsp
  movq %rsp,%rdi
  call run
  testl %eax,%eax
  jne 1f
  movl $1,%eax
  movl $1,%edi
  movq %rsp,%rsi
  movl $8,%edx
  syscall
  xorl %eax,%eax
1: movl %eax,%edi
  movl $60,%eax
  syscall
.section .note.GNU-stack,"",@progbits
