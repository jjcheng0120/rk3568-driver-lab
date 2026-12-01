#!/bin/sh
# 把编译好的 .ko 和用户态程序推到板子
#   ./scripts/deploy.sh          用 adb
#   ./scripts/deploy.sh ssh      用 ssh（改 BOARD=root@ip）
set -e
cd "$(dirname "$0")/.."

MODE="${1:-adb}"
DEST=/root/drv

push_file() {
  if [ "$MODE" = "ssh" ]; then
    scp -q "$1" "${BOARD:-root@192.168.1.100}:$2"
  else
    adb push "$1" "$2" >/dev/null
  fi
}

run() {
  if [ "$MODE" = "ssh" ]; then
    ssh "${BOARD:-root@192.168.1.100}" "$1"
  else
    adb shell "$1"
  fi
}

run "mkdir -p $DEST"

for ko in $(find kernel -name '*.ko'); do
  push_file "$ko" "$DEST/"
  echo "推送 $ko"
done

if [ -d user/build ]; then
  for bin in user/build/*; do
    [ -x "$bin" ] || continue
    push_file "$bin" "$DEST/"
    echo "推送 $bin"
  done
fi

run "chmod +x $DEST/* 2>/dev/null || true"
echo "完成：板子上在 $DEST"
