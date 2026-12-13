/* i386 の一番小さい試し: libc なしで int $0x80 の write と exit だけ (tests/ia32/build.sh) */
	.text
	.globl _start
_start:
	movl $4, %eax          /* write */
	movl $1, %ebx
	movl $msg, %ecx
	movl $len, %edx
	int $0x80
	movl $1, %eax          /* exit */
	movl $42, %ebx
	int $0x80
	.data
msg:	.ascii "hello from i386 (int 0x80)\n"
	len = . - msg
