#!/bin/sh
# 编译所有模块，产物在各自的目录里（*.ko）
set -e
cd "$(dirname "$0")/.."

if [ -z "$KDIR" ]; then
  KDIR="$HOME/rk3568_linux_sdk/kernel"
fi

if [ ! -f "$KDIR/Makefile" ]; then
  echo "[错误] 找不到内核源码：$KDIR"
  echo "       请 export KDIR=/path/to/kernel"
  exit 2
fi

make -C kernel KDIR="$KDIR" "$@"

echo
echo "== 产物 =="
find kernel -name '*.ko' -exec ls -lh {} \;
