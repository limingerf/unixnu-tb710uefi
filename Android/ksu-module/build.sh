#!/bin/sh
# 打包模块 zip。支持两种方式切换槽位：
#   1. Android 14+ AIDL IBootControl HAL（通过系统自带 `service call` 直接调用，无需额外二进制）；
#   2. 可选传入外部 bootctl 二进制（HIDL bootctrl@1.x 兼容）。
set -e
here=$(cd "$(dirname "$0")" && pwd)
bootctl_path=""
out=""
if [ -n "$1" ] && [ -f "$1" ]; then
  bootctl_path="$1"
  out=${2:-$PWD/unixnu-tb710fu-slotarm.zip}
else
  out=${1:-$PWD/unixnu-tb710fu-slotarm.zip}
fi
work=$(mktemp -d)
cp "$here/module.prop" "$here/service.sh" "$here/action.sh" "$here/customize.sh" "$work/"
chmod 755 "$work/service.sh" "$work/action.sh"
files="module.prop service.sh action.sh customize.sh"
if [ -n "$bootctl_path" ]; then
  cp "$bootctl_path" "$work/bootctl"
  chmod 755 "$work/bootctl"
  files="$files bootctl"
fi
rm -f "$out"
(cd "$work" && zip -q -r "$out" $files)
rm -rf "$work"
echo "$out"
