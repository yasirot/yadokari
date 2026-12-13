#!/bin/sh
# Ubuntu の i386 の python3 で標準の試験の一部を回す (py32.sh と同じ置き場)。$@ に試験の名前
export LD_LIBRARY_PATH=/opt/i386/usr/lib/i386-linux-gnu:/opt/i386/lib/i386-linux-gnu
export PYTHONHOME=/opt/i386/usr
cd /tmp
exec /opt/i386/usr/bin/python3.12 -m test -j0 --timeout 300 "$@"