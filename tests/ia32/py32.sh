#!/bin/sh
# Ubuntu の i386 の python3 (dpkg -x で /opt/i386 に展開したもの) で py32.py を動かす
export LD_LIBRARY_PATH=/opt/i386/usr/lib/i386-linux-gnu:/opt/i386/lib/i386-linux-gnu
export PYTHONHOME=/opt/i386/usr
exec /opt/i386/usr/bin/python3.12 "$(dirname "$0")/py32.py"