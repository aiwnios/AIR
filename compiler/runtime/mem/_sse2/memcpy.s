/* musl 1.2.5 src/string/x86_64/memcpy.s, MIT (see ../COPYRIGHT). */
.global air_memcpy_sse2
.global air_memcpy_fwd
.hidden air_memcpy_fwd
.type air_memcpy_sse2,@function
air_memcpy_sse2:
air_memcpy_fwd:
	mov %rdi,%rax
	cmp $8,%rdx
	jc 1f
	test $7,%edi
	jz 1f
2:	movsb
	dec %rdx
	test $7,%edi
	jnz 2b
1:	mov %rdx,%rcx
	shr $3,%rcx
	rep
	movsq
	and $7,%edx
	jz 1f
2:	movsb
	dec %edx
	jnz 2b
1:	ret
