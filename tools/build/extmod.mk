# yadokari: /lib/modules/<版>/build の GNUmakefile (tools/build/lkl-extmod.sh が置く)。make は Makefile より先にこれを読む。
# 引数なしの make -C /lib/modules/$(uname -r)/build M=$PWD (DKMS も) で LKL 向けにビルドできるよう、カーネルをビルドした
# ときの変数を付けて Makefile を動かし直す。コマンドラインの変数は、kbuild が自分を呼び直すときにも MAKEFLAGS で渡る。
# CROSS_COMPILE を空にして、ld、ar、objcopy などはディストリの (ELF の) binutils にする。コンパイルは scripts/lkl-cc で、
# モジュールは clang の --target=x86_64-pc-cygwin-elf (要るのは clang)
ydk-dir := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
ydk-vars := ARCH=lkl CROSS_COMPILE= CLANG_TARGET_FLAGS=x86_64-pc-cygwin LLVM_IAS=1 CC=$(ydk-dir)/scripts/lkl-cc

ydk-goals := $(or $(MAKECMDGOALS),__ydk_default)
.PHONY: $(ydk-goals) __ydk_sub
$(ydk-goals): __ydk_sub
	@:
__ydk_sub:
	@$(MAKE) -f $(ydk-dir)/Makefile $(ydk-vars) $(MAKECMDGOALS)
