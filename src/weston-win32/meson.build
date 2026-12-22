# yadokari の win32-rail のバックエンド (tools/build/ydkg-rail.sh が libweston/backend-win32/ に写す)
if not get_option('backend-win32')
	subdir_done()
endif

config_h.set('BUILD_WIN32_COMPOSITOR', '1')

# backend-rdp.h (rdprail-shell との口の型) が FreeRDP のヘッダーを引き込む (関数は使わない。ヘッダーだけの依存は
# winpr のヘッダーの場所が渡らなかったので、ふつうの依存にする)
dep_frdp_w32 = dependency('freerdp2', version: '>= 2.2.0')
dep_wpr_w32 = dependency('winpr2', version: '>= 2.2.0')

# 日本語入力の text-input-unstable-v3 (weston-mirror の protocol/meson.build には無い)
ti3_xml = join_paths(dir_wp_base, 'unstable', 'text-input', 'text-input-unstable-v3.xml')
ti3_server_h = custom_target(
	'text-input-unstable-v3-server-protocol.h',
	input: ti3_xml,
	output: 'text-input-unstable-v3-server-protocol.h',
	command: [ prog_scanner, 'server-header', '@INPUT@', '@OUTPUT@' ],
)
ti3_code = custom_target(
	'text-input-unstable-v3-protocol.c',
	input: ti3_xml,
	output: 'text-input-unstable-v3-protocol.c',
	command: [ prog_scanner, 'private-code', '@INPUT@', '@OUTPUT@' ],
)

# HiDPI の wp_fractional_scale_v1 (weston-mirror の protocol/meson.build には無い。fracscale.c)
fs1_xml = join_paths(dir_wp_base, 'staging', 'fractional-scale', 'fractional-scale-v1.xml')
fs1_server_h = custom_target(
	'fractional-scale-v1-server-protocol.h',
	input: fs1_xml,
	output: 'fractional-scale-v1-server-protocol.h',
	command: [ prog_scanner, 'server-header', '@INPUT@', '@OUTPUT@' ],
)
fs1_code = custom_target(
	'fractional-scale-v1-protocol.c',
	input: fs1_xml,
	output: 'fractional-scale-v1-protocol.c',
	command: [ prog_scanner, 'private-code', '@INPUT@', '@OUTPUT@' ],
)

# 1 色の 1x1 の wl_buffer (入れ子の KWin 6.8 に要る。singlepix.c)
spb1_xml = join_paths(dir_wp_base, 'staging', 'single-pixel-buffer', 'single-pixel-buffer-v1.xml')
spb1_server_h = custom_target(
	'single-pixel-buffer-v1-server-protocol.h',
	input: spb1_xml,
	output: 'single-pixel-buffer-v1-server-protocol.h',
	command: [ prog_scanner, 'server-header', '@INPUT@', '@OUTPUT@' ],
)
spb1_code = custom_target(
	'single-pixel-buffer-v1-protocol.c',
	input: spb1_xml,
	output: 'single-pixel-buffer-v1-protocol.c',
	command: [ prog_scanner, 'private-code', '@INPUT@', '@OUTPUT@' ],
)

# アプリの D3D12 のテクスチャを読み戻さずに受ける ydk_gpu_v1 (yadokari だけのプロトコル。gpubuf.c)
ydkgpu_xml = files('ydk-gpu-v1.xml')
ydkgpu_server_h = custom_target(
	'ydk-gpu-v1-server-protocol.h',
	input: ydkgpu_xml,
	output: 'ydk-gpu-v1-server-protocol.h',
	command: [ prog_scanner, 'server-header', '@INPUT@', '@OUTPUT@' ],
)
ydkgpu_code = custom_target(
	'ydk-gpu-v1-protocol.c',
	input: ydkgpu_xml,
	output: 'ydk-gpu-v1-protocol.c',
	command: [ prog_scanner, 'private-code', '@INPUT@', '@OUTPUT@' ],
)

# linux-dmabuf v4 (gpubuf.c。dmabuf は共有テクスチャの fd)。libweston の中のものは private-code で使えないので作る
ldmabuf_xml = join_paths(dir_wp_base, 'unstable', 'linux-dmabuf', 'linux-dmabuf-unstable-v1.xml')
ldmabuf_server_h = custom_target(
	'w32-linux-dmabuf-unstable-v1-server-protocol.h',
	input: ldmabuf_xml,
	output: 'w32-linux-dmabuf-unstable-v1-server-protocol.h',
	command: [ prog_scanner, 'server-header', '@INPUT@', '@OUTPUT@' ],
)
ldmabuf_code = custom_target(
	'w32-linux-dmabuf-unstable-v1-protocol.c',
	input: ldmabuf_xml,
	output: 'w32-linux-dmabuf-unstable-v1-protocol.c',
	command: [ prog_scanner, 'private-code', '@INPUT@', '@OUTPUT@' ],
)

# 入れ子のコンポジタのための IME と窓の枠 (yadokari だけのプロトコル。textinput.c、src/ydk-nest)
ydknest_xml = files('ydk-nest-v1.xml')
ydknest_server_h = custom_target(
	'ydk-nest-v1-server-protocol.h',
	input: ydknest_xml,
	output: 'ydk-nest-v1-server-protocol.h',
	command: [ prog_scanner, 'server-header', '@INPUT@', '@OUTPUT@' ],
)
ydknest_code = custom_target(
	'ydk-nest-v1-protocol.c',
	input: ydknest_xml,
	output: 'ydk-nest-v1-protocol.c',
	command: [ prog_scanner, 'private-code', '@INPUT@', '@OUTPUT@' ],
)

# Windows の枠を求めるアプリの xdg-decoration (frame.c。weston-mirror の protocol/meson.build には無い)。要求の型に
# xdg_toplevel を使うので、xdg-shell の interface も自分で持つ (libweston-desktop のものは隠してある。libwayland は
# interface を名前で比べる)
xdeco_xml = join_paths(dir_wp_base, 'unstable', 'xdg-decoration', 'xdg-decoration-unstable-v1.xml')
xdeco_server_h = custom_target(
	'xdg-decoration-unstable-v1-server-protocol.h',
	input: xdeco_xml,
	output: 'xdg-decoration-unstable-v1-server-protocol.h',
	command: [ prog_scanner, 'server-header', '@INPUT@', '@OUTPUT@' ],
)
xdeco_code = custom_target(
	'xdg-decoration-unstable-v1-protocol.c',
	input: xdeco_xml,
	output: 'xdg-decoration-unstable-v1-protocol.c',
	command: [ prog_scanner, 'private-code', '@INPUT@', '@OUTPUT@' ],
)
w32xdg_code = custom_target(
	'w32-xdg-shell-protocol.c',
	input: join_paths(dir_wp_base, 'stable', 'xdg-shell', 'xdg-shell.xml'),
	output: 'w32-xdg-shell-protocol.c',
	command: [ prog_scanner, 'private-code', '@INPUT@', '@OUTPUT@' ],
)

plugin_win32 = shared_library(
	'win32-backend',
	[ 'win32.c', 'w32api.c', 'clip.c', 'textinput.c', 'gpubuf.c', 'fracscale.c', 'singlepix.c', 'monitors.c', 'frame.c',
	  ti3_server_h, ti3_code, fs1_server_h, fs1_code, spb1_server_h, spb1_code, ydkgpu_server_h, ydkgpu_code, ldmabuf_server_h, ldmabuf_code,
	  ydknest_server_h, ydknest_code, xdeco_server_h, xdeco_code, w32xdg_code, presentation_time_server_protocol_h ],
	include_directories: common_inc,
	dependencies: [
		dep_threads,
		dep_libweston_private,
		dep_frdp_w32,
		dep_wpr_w32,
	],
	name_prefix: '',
	install: true,
	install_dir: dir_module_libweston,
)
env_modmap += 'win32-backend.so=@0@;'.format(plugin_win32.full_path())
