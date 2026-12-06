# psoreplay: Waydroid で失敗した D3D12 のパイプラインを Windows で作り直す

Waydroid（GPU の道、`native_gpu`）でアプリが終了コード 14 で終わる件（Mesa の `create_gfx_pipeline_state` の
`std::_Exit(hr)`、hr は `E_OUTOFMEMORY`）を、yadokari の外で
確かめるための道具。

## 1. Mesa に書き出しを足す（調べもの用。コミットする Mesa には入れない）

`mesa-psodump.patch` を、`tools/build/mesa-android.sh` が作る WSL2 の木（`/root/noble/root/mesa-android`）に当てて
`ninja -C build-android` だけを回し、`libgallium_dri.so` を strip して Waydroid の overlay
（`/var/lib/waydroid/overlay/vendor/lib64/`）に入れる。パッチの中身:

- ルートシグネチャを作るたびに blob を `/data/local/tmp/pso/rs_<pid>_<ポインタ>.bin` に書く
- パイプラインが失敗したら、3 回作り直し、古い形（`GraphicsDescV0()`）でも試し、記述を 1 か所ずつ変えて試し（DSV、
  ブレンド、ラスタライザー、サンプルマスク、ストリップの切れ目、入力レイアウト、GS、PS）、その結果を logcat（`MESA`）に出す
- 記述、シェーダー、入力レイアウト、意味の名前を `/data/local/tmp/pso/fail_<pid>_<n>_*` に書く
- Windows のスレッドで作り直す試し（`kernel32.dll!CreateThread`。ydkproc の `dxg.c` の `native_allow` に足したときだけ動く。
  閉じ込めを緩めるので、試した後は戻す）

`/data/local/tmp/pso` は先に作って 777 にしておく（アプリの uid が書く）。

## 2. Windows で作り直す

MSYS2 の mingw でビルドする:

```sh
x86_64-w64-mingw32-g++ -O1 -static -o replay.exe replay.cpp -ld3d12 -ldxgi -ldxguid -lpsapi
x86_64-w64-mingw32-gcc -O1 -static -o sbrun.exe sbrun.c -luserenv
```

```
replay.exe <書き出したフォルダ> <pid> <n> [GPU の名前の一部] [switch|teb [スタックの KB]]
```

- 環境変数 `REPLAY_FL=generic`（Mesa と同じく `D3D_FEATURE_LEVEL_1_0_GENERIC`）、`REPLAY_FACTORY=1`
  （`D3D12GetInterface(CLSID_D3D12DeviceFactory)`）、`REPLAY_DXCORE=1`（DXCore のアダプター）、`REPLAY_OCCUPY=<地図>`
  （`vamap.ps1` で取った yadokari のプロセスのアドレス空間を予約してふさぐ）
- `switch` / `teb`: 別に確保したスタックに移って作る。`teb` は TEB の StackBase と StackLimit も yadokari と同じにする
- `sbrun.exe <0|1> replay.exe ...`: ydkproc と同じ AppContainer（`yadokari.ydkproc`）で動かす。1 なら同じミティゲーションも。
  書き出したフォルダと replay.exe に `ALL APPLICATION PACKAGES`（`*S-1-15-2-1`）の読みを足しておく

2026-12-02 の結果は、どの組み合わせでも `S_OK`（internal/history/waydroid-log.md の「終了コード 14」）。
