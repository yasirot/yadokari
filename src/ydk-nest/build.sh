#!/bin/sh
# ydk-nest をビルドする (Linux の中で。libwayland-client と wayland-scanner が要る)。使い方: build.sh 出力のファイル
set -e
S=$(cd "$(dirname "$0")" && pwd)
O=${1:-ydk-nest}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
wayland-scanner client-header "$S/input-method-unstable-v2.xml" "$T/input-method-unstable-v2-client-protocol.h"
wayland-scanner private-code "$S/input-method-unstable-v2.xml" "$T/input-method-unstable-v2-protocol.c"
wayland-scanner client-header "$S/ext-data-control-v1.xml" "$T/ext-data-control-v1-client-protocol.h"
wayland-scanner private-code "$S/ext-data-control-v1.xml" "$T/ext-data-control-v1-protocol.c"
wayland-scanner client-header "$S/../weston-win32/ydk-nest-v1.xml" "$T/ydk-nest-v1-client-protocol.h"
wayland-scanner private-code "$S/../weston-win32/ydk-nest-v1.xml" "$T/ydk-nest-v1-protocol.c"
wayland-scanner client-header "$S/../weston-win32/ydk-gpu-v1.xml" "$T/ydk-gpu-v1-client-protocol.h"
wayland-scanner private-code "$S/../weston-win32/ydk-gpu-v1.xml" "$T/ydk-gpu-v1-protocol.c"
${CC:-cc} -O2 -Wall -Wno-format-truncation -I"$T" -o "$O" "$S/ydk-nest.c" "$T/input-method-unstable-v2-protocol.c" "$T/ydk-nest-v1-protocol.c" \
	"$T/ydk-gpu-v1-protocol.c" "$T/ext-data-control-v1-protocol.c" \
	$(pkg-config --cflags --libs wayland-client)
