#!/bin/bash
# WSL2側のビルドツールの有無を表示する
for t in x86_64-w64-mingw32-gcc gcc make git bc flex bison python3; do
  printf '%-26s ' "$t"
  command -v "$t" || echo MISSING
done
x86_64-w64-mingw32-gcc --version 2>/dev/null | head -1
