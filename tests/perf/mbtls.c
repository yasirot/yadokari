__thread long so_tls;
long so_tls_bump(long n)
{
	for (long i = 0; i < n; i++) {
		so_tls += i;
		__asm__ volatile("" ::: "memory");
	}
	return so_tls;
}
