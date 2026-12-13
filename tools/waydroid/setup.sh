#!/bin/bash
# Waydroid の Android を yadokari で動かすための手当て (root で。waydroid init の後に 1 回。何度動かしてもよい)。
# 中身と理由は internal/android.md。Android のイメージは Waydroid の overlay (/var/lib/waydroid/overlay。イメージの上に重なる) に写しを
# 置いて変える (overlay の中の写しを消せば元に戻る)。セッションを起動し直すと効く。
#   ydk -n waydroid -- bash /mnt/c/path/to/yadokari/tools/waydroid/setup.sh
#   既定では 32 ビットのプログラムも動かす (yadokari の ydkproc32.exe。internal/ia32.md)。前に当てた 32 ビットの手当てが
#   あれば、overlay の写しを消して元に戻す
#   --no32: 32 ビットを止める手当て (サービスを止める、ABI を x86_64 だけにする、音声の HAL の入れ物、omx を外す、
#   packages.xml の ABI) を当てる (ydkproc32.exe の無い yadokari のとき)。--keep32 は前の名残 (既定と同じ)
set -u
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
W=/var/lib/waydroid
O=$W/overlay
KEEP32=1
[ "${1:-}" = --no32 ] && KEEP32=0
[ "$(id -u)" = 0 ] || { echo "root で動かしてください"; exit 1; }
[ -f $W/waydroid.cfg ] || { echo "先に waydroid init をしてください"; exit 1; }
if ! command -v gcc >/dev/null; then
	echo "== 音声の HAL の入れ物をビルドするので gcc を入れます"
	DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends gcc >/dev/null
	command -v gcc >/dev/null || { echo "gcc を入れられません"; exit 1; }
fi

# 元のイメージを読む: セッションが動いていればその rootfs、無ければイメージを読むだけでマウントする
R=$W/rootfs
if [ ! -f $R/system/build.prop ]; then
	img=$(python3 -c 'import configparser; c = configparser.ConfigParser(); c.read("/var/lib/waydroid/waydroid.cfg"); print(c["waydroid"].get("images_path", "/var/lib/waydroid/images"))')
	R=$(mktemp -d)
	trap 'umount "$R/vendor" 2>/dev/null; umount "$R" 2>/dev/null; rmdir "$R"' EXIT
	mount -o ro,loop "$img/system.img" "$R" && mount -o ro,loop "$img/vendor.img" "$R/vendor" ||
		{ echo "$img のイメージをマウントできません"; exit 1; }
fi

# イメージの中のパス → overlay の写し (無ければ作る) のパス
put() {
	local dst=$O/$1
	mkdir -p "$(dirname "$dst")"
	[ -f "$dst" ] || cp -a "$R/$1" "$dst"
	echo "$dst"
}
is32() { [ "$(head -c 5 "$1" | od -An -tx1 | tr -d ' \n')" = 7f454c4601 ]; }

if [ $KEEP32 = 1 ]; then
	# 前に当てた 32 ビットの手当ての写しを消す (overlay の写しを消せばイメージの元のものになる)
	for f in system/etc/init/hw/init.rc vendor/etc/init/boringssl_self_test.rc system/etc/init/hw/init.zygote64_32.rc \
		vendor/etc/vintf/manifest.xml system/build.prop vendor/build.prop vendor/odm/etc/build.prop \
		vendor/bin/hw/android.hardware.audio.service; do
		rm -f "$O/$f"
	done
	# 32 ビットのサービスに disabled を付けた rc (下の 1. が作るもの) と、音声の HAL の rc (3.) だけを消す
	bins32=$(for f in "$R"/system/bin/* "$R"/system/bin/hw/* "$R"/vendor/bin/* "$R"/vendor/bin/hw/*; do
		[ -f "$f" ] && is32 "$f" && echo "${f#$R}"
	done)
	for rc in $(cd "$R" && ls system/etc/init/*.rc vendor/etc/init/*.rc 2>/dev/null); do
		[ -f "$O/$rc" ] || continue
		for b in $bins32; do
			if grep -qE "^service [^ ]+ $b( |$)" "$R/$rc"; then
				rm -f "$O/$rc"
				break
			fi
		done
	done
	rm -f "$O/vendor/etc/init/android.hardware.audio.service.rc" "$O/system/etc/init/init.waydroid.rc"
	echo "== 32 ビットの手当てを外しました (32 ビットのプログラムを ydkproc32 で動かします)"
else
# 1. 32 ビットの x86 のプログラムは動かない (yadokari が 32 ビットを動かせないとき)
#  - 32 ビットの自己試験 (失敗すると reboot_on_failure で Android ごと再起動する): 起動の条件を立たない名前に替える
for f in system/etc/init/hw/init.rc vendor/etc/init/boringssl_self_test.rc; do
	[ -f "$R/$f" ] || continue
	sed -i 's/property:ro\.product\.cpu\.abilist32=\*/property:ro.yadokari.abi32_unsupported=*/' "$(put $f)"
done
#  - zygote の 32 ビット側 (落ちるたびに 64 ビットの zygote も起動し直させる) を外す
d=$(put system/etc/init/hw/init.zygote64_32.rc)
awk '/^service zygote_secondary /{skip=1; next} /^service /{skip=0} !skip' "$d" > "$d.new" && mv "$d.new" "$d"
#  - 32 ビットのプログラムを動かすサービスに disabled を付ける (落ちては起動し直すのを止める)
bins=$(for f in "$R"/system/bin/* "$R"/system/bin/hw/* "$R"/vendor/bin/* "$R"/vendor/bin/hw/*; do
	[ -f "$f" ] && is32 "$f" && echo "${f#$R}"
done)
for rc in $(cd "$R" && ls system/etc/init/*.rc vendor/etc/init/*.rc); do
	hit=
	for b in $bins; do
		grep -qE "^service [^ ]+ $b( |$)" "$R/$rc" && hit=1
	done
	[ -n "$hit" ] || continue
	d=$(put "$rc")
	for b in $bins; do
		awk -v b="$b" '{print} $1=="service" && $3==b {print "    disabled"}' "$d" > "$d.new" && mv "$d.new" "$d"
	done
	awk '!(prev=="    disabled" && $0=="    disabled"){print} {prev=$0}' "$d" > "$d.new" && mv "$d.new" "$d"
done
echo "== 32 ビットのプログラムのサービスを止めました: $(echo $bins | wc -w) 個"
#  - 止めたサービスの HIDL の HAL を vendor の manifest から外す。宣言が残っていると、使う側が HAL の来るのを待ち続ける:
#    MediaProvider は onCreate の MediaCodec で android.hardware.media.omx (32 ビットだけ) を待ち、100 秒ごとに ANR で
#    殺されていた。外せば MediaCodec は 64 ビットの Codec2 (mediaswcodec) を使う。外すのは、互換表で任意 (optional) の
#    もので、サービスの実行ファイル (/vendor/bin/hw/<名前>@<版>-service) が 32 ビットだけのもの
python3 - "$R" "$(put vendor/etc/vintf/manifest.xml)" <<'EOF'
import os, re, sys
root, dst = sys.argv[1], sys.argv[2]
src = open(os.path.join(root, 'vendor/etc/vintf/manifest.xml')).read()
def is32(p):
    try:
        return open(p, 'rb').read(5) == b'\x7fELF\x01'
    except OSError:
        return False
optional = set()
for d in ('system/etc/vintf',):
    for f in os.listdir(os.path.join(root, d)):
        if f.startswith('compatibility_matrix'):
            for m in re.finditer(r'<hal format="hidl" optional="true">\s*<name>([^<]+)</name>', open(os.path.join(root, d, f)).read()):
                optional.add(m.group(1))
dropped = []
def drop(m):
    block = m.group(0)
    if 'format="hidl"' not in block:
        return block
    name = re.search(r'<name>([^<]+)</name>', block).group(1)
    ver = re.search(r'<version>([^<]+)</version>', block)
    exe = os.path.join(root, 'vendor/bin/hw', '%s@%s-service' % (name, ver.group(1) if ver else ''))
    if name in optional and is32(exe):
        dropped.append(name)
        return ''
    return block
out = re.sub(r'[ \t]*<hal\b.*?</hal>\n', drop, src, flags=re.S)
open(dst, 'w').write(out)
print('== manifest から外した HAL: %s' % (', '.join(dropped) or 'なし'))
EOF

# 2. 64 ビットの ABI だけを名乗る (前に起動したデータに残った ABI は 7.)。ro.product.cpu.abilist32 が空でないと、system_server が起動の終わりに 32 ビットの
#    zygote に知らせようとして落ちる (ZygoteProcess.bootCompleted)。init は product、odm、vendor、system の順に
#    ro.<区画>.product.cpu.abilist* を見る
for f in system/build.prop vendor/build.prop vendor/odm/etc/build.prop; do
	[ -f "$R/$f" ] || continue
	sed -i -E 's/^(ro\.[a-z]+\.product\.cpu\.abilist)=.*/\1=x86_64/; s/^(ro\.[a-z]+\.product\.cpu\.abilist32)=.*/\1=/' "$(put $f)"
done
echo "== ABI を x86_64 だけにしました"

# 3. 音声の HAL のサービス (android.hardware.audio.service) は 32 ビットだけ。無いと audioserver が HAL を、system_server の
#    AudioService が audioserver を待ち続けて起動が止まる。実装の 64 ビットの .so を読む入れ物を作って置く
mkdir -p $O/vendor/bin/hw
bash "$HERE/audiohal/build.sh" $O/vendor/bin/hw/android.hardware.audio.service || { echo "ビルドできません"; exit 1; }
for rc in vendor/etc/init/android.hardware.audio.service.rc system/etc/init/init.waydroid.rc; do
	[ -f "$R/$rc" ] || continue
	d=$(put $rc)
	awk '$1=="service" {svc=$2} !(svc=="vendor.audio-hal" && $1=="disabled") {print}' "$d" > "$d.new" && mv "$d.new" "$d"
done
echo "== 音声の HAL を 64 ビットの入れ物で動かします"
fi

# 4. /dev/input の rc (前の setup.sh が置いたもの) を消す。Waydroid の hwcomposer は /dev/input を自分で作る。作れなかったのは、
#    LKL の tmpfs (MMU が無いので ramfs) の根の権限が 755 だったため。LKL のパッチ 0040 で Linux と同じ 1777 にした
rm -f $O/system/etc/init/yadokari.rc
# 5. Android のプロパティ (waydroid.cfg の [properties] に書き、waydroid upgrade で作り直されても残す)
#  - 描画: native_gpu のとき ydkd が Waydroid の overlay に GPU の道の部品を置き (/var/lib/waydroid/ydk-gpu.list がある)、
#    起動のたびに waydroid_base.prop の gralloc と EGL を合わせる (部品があれば gbm と mesa、無ければソフトウェアの default と
#    swiftshader。src/ydkd/waydroid.c)。ここでも同じに合わせ (ydkd を起動し直す前に Waydroid を動かすとき)、waydroid.cfg には書かない
#  - ART の JIT は Android の既定のまま使う (前は切っていた。JIT の置き場の memfd を yadokari が予約だけの区画にして、
#    触った分しかコミットしなくなった。internal/android.md)。前の setup.sh が書いた usejit=false などは消す。切りたいときは
#    waydroid.cfg の [properties] に dalvik.vm.usejit = false と書いて waydroid upgrade -o
#  - 32 ビットを動かさないとき (--no32) だけ: installd は既定で 32 ビットの dex2oat32 を起動するので 64 ビットを
#    使わせる
python3 - "$KEEP32" <<'EOF'
import configparser, sys
import os
keep32 = sys.argv[1] == "1"
cfg = "/var/lib/waydroid/waydroid.cfg"
gpu = os.path.exists("/var/lib/waydroid/ydk-gpu.list")
want = {}
# gralloc と EGL は ydkd が起動のたびに waydroid_base.prop に合わせる (src/ydkd/waydroid.c)。ここでも同じに合わせ、
# waydroid.cfg からは消す (前の setup.sh が書いたもの)
if gpu:
    base_only = {"ro.hardware.gralloc": "gbm", "ro.hardware.egl": "mesa", "gralloc.gbm.device": "/dev/dri/renderD128"}
else:
    base_only = {"ro.hardware.gralloc": "default", "ro.hardware.egl": "swiftshader"}
if not keep32:
    want["dalvik.vm.dex2oat64.enabled"] = "true"
drop = ["dalvik.vm.usejit", "dalvik.vm.usejitprofiles", "pm.dexopt.install", "pm.dexopt.bg-dexopt"]
if keep32:
    drop.append("dalvik.vm.dex2oat64.enabled")
drop += ["ro.hardware.gralloc", "ro.hardware.egl", "gralloc.gbm.device"]
c = configparser.ConfigParser()
c.optionxform = str
c.read(cfg)
if not c.has_section("properties"):
    c.add_section("properties")
for k in drop:
    c.remove_option("properties", k)
for k, v in want.items():
    c["properties"][k] = v
with open(cfg, "w") as f:
    c.write(f)
base = "/var/lib/waydroid/waydroid_base.prop"
both = dict(base_only, **want)
lines = [l for l in open(base).read().splitlines() if l.split("=", 1)[0] not in both and l.split("=", 1)[0] not in drop]
lines += [k + "=" + v for k, v in both.items()]
open(base, "w").write("\n".join(lines) + "\n")
EOF
if [ -f /var/lib/waydroid/ydk-gpu.list ]; then
	echo "== プロパティ: gralloc=gbm、egl=mesa (GPU の道。ydkd が部品を置いた) (JIT は Android の既定のまま)"
else
	echo "== プロパティ: gralloc=default、egl=swiftshader (JIT は Android の既定のまま)"
fi
# 7. 2. より前に Android を起動したデータには、PackageManager が覚えた 32 ビットの ABI が残る (調べ直すのは最初の起動と
#    アップデートのときだけ)。WebView (32 ビットを優先する use32bitAbi) は primaryCpuAbi=x86 のままで、ページを描く
#    プロセス (WebView zygote) を 32 ビットの zygote に頼んで失敗した。Android が止まっているときに packages.xml を直す
if [ $KEEP32 = 1 ]; then
	:
elif lxc-info -P $W/lxc -n waydroid -s 2>/dev/null | grep -q RUNNING; then
	echo "== Android が動いているので、packages.xml の ABI は直しません (セッションを止めてからもう一度動かしてください)"
else
	for f in /home/*/.local/share/waydroid/data/system/packages{,-backup}.xml \
		/root/.local/share/waydroid/data/system/packages{,-backup}.xml; do
		[ -f "$f" ] && python3 "$HERE/pkgabi.py" "$f"
	done
	echo "== packages.xml の 32 ビットの ABI を確かめました"
fi

# 8. コンテナの cgroup を書けるようにする (Waydroid の LXC の設定。waydroid init で作り直すと戻る)。読むだけ (cgroup:ro) だと
#    Android はアプリを cgroup に入れられず (createProcessGroup failed)、system_server が落ちて zygote が起動し直すとき、
#    init が zygote の cgroup からプロセスグループ (アプリも入る) を SIGKILL する片付けが空振りして、古いアプリが全部
#    残った。新しいアプリが揃うたびに Windows のコミットが積み上がり、2026-12-01 にホストの commit を使い切った
#    (internal/android.md)。LKL は cgroup の名前空間があるので、コンテナからは自分の cgroup の下しか見えない
c=$W/lxc/waydroid/config
if [ -f $c ] && grep -q '^lxc.mount.auto = cgroup:ro ' $c; then
	[ -f $c.bak-cgroup ] || cp -a $c $c.bak-cgroup
	sed -i 's/^lxc.mount.auto = cgroup:ro /lxc.mount.auto = cgroup:rw /' $c
	echo "== LXC: cgroup を書けるようにしました (lxc.mount.auto = cgroup:rw)"
fi
echo "済みました。セッションを起動し直すと効きます"
