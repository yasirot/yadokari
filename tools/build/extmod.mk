# yadokari: /lib/modules/<版>/build の GNUmakefile (tools/build/lkl-extmod.sh が置く)。make は Makefile より先にこれを読む。
# 引数なしの make -C /lib/modules/$(uname -r)/build M=$PWD (DKMS も) で LKL 向けにビルドできるよう、変数を付けて
# Makefile を動かし直す。コマンドラインの変数は、kbuild が自分を呼び直すときにも MAKEFLAGS で渡る。
# CROSS_COMPILE を空にして、ld、ar、objcopy などはディストリの (ELF の) binutils にする。コンパイルは scripts/lkl-mcc
# (ディストリの gcc の -mabi=ms。要るのは gcc)。この木の設定 (include/config/auto.conf など) は、lkl-extmod.sh が gcc で
# 評価し直してあるので、kbuild は gcc のオプションを付ける。DKMS が付ける CC=clang なども、ここで上書きする。
# CONFIG_X86 と CONFIG_X86_64 は外部モジュールの Kbuild にだけ見せる: モジュールは x86-64 の機械語で、Kbuild はこれで
# x86 向けのソース (SIMD のコードとアセンブリ) を選ぶ。CPU の機能は <asm/cpufeature.h> (LKL のパッチ 0048) が答える。
# カーネルの設定 (.config と autoconf.h) には無いので、C のヘッダは LKL のまま
ydk-dir := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
ydk-vars := ARCH=lkl CROSS_COMPILE= CC=$(ydk-dir)/scripts/lkl-mcc LLVM= LD=ld CONFIG_X86=y CONFIG_X86_64=y

ydk-goals := $(or $(MAKECMDGOALS),__ydk_default)
.PHONY: $(ydk-goals) __ydk_sub
$(ydk-goals): __ydk_sub
	@:
__ydk_sub:
	@$(MAKE) -f $(ydk-dir)/Makefile $(ydk-vars) $(MAKECMDGOALS)
