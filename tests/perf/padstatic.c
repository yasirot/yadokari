#define S8 "nop;nop;nop;nop;nop;nop;nop;nop;"
#define S64 S8 S8 S8 S8 S8 S8 S8 S8
#define S512 S64 S64 S64 S64 S64 S64 S64 S64
#define S4K S512 S512 S512 S512 S512 S512 S512 S512
#define S32K S4K S4K S4K S4K S4K S4K S4K S4K
#define S256K S32K S32K S32K S32K S32K S32K S32K S32K
#define S2M S256K S256K S256K S256K S256K S256K S256K S256K
__asm__(".text\n.globl padfn\npadfn:\n" PADMB "\nret\n");
int main(void) { return 0; }