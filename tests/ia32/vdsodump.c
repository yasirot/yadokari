/* AT_SYSINFO_EHDR のページを argv[1] に書き出す (静的リンク。vDSO の表を readelf で確かめる) */
#include <stdio.h>
#include <sys/auxv.h>
int main(int argc, char **argv)
{
	unsigned long v = getauxval(AT_SYSINFO_EHDR);
	printf("vdso at %#lx sysinfo %#lx\n", v, getauxval(AT_SYSINFO));
	FILE *f = fopen(argv[1], "wb");
	fwrite((void *)v, 1, 4096, f);
	fclose(f);
	return 0;
}