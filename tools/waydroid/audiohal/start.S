/* bionic の動的な実行ファイルの入口 (crtbegin_dynamic と同じ): rsp が引数の並びを指す */
	.text
	.globl _start
_start:
	mov %rsp, %rdi
	and $-16, %rsp
	call start_c
	hlt
	.section .note.GNU-stack,"",@progbits
