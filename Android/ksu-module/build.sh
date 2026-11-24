#!/bin/sh
# 打包模块 zip。bootctl 是 AOSP 的 boot control 客户端（HIDL android.hardware.boot@1.x），
# 很多定制 ROM 不自带，需要从 recovery ramdisk 里取一份（例如 TWRP/OrangeFox 的 system/bin/bootctl）。
# 本仓库不保存这个二进制。
set -e
[ -f "$1" ] || { echo "usage: $0 /path/to/bootctl [output.zip]"; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
out=${2:-$PWD/unixnu-tb710fu-slotarm.zip}
work=$(mktemp -d)
cp "$here/module.prop" "$here/service.sh" "$here/action.sh" "$here/customize.sh" "$work/"
cp "$1" "$work/bootctl"
chmod 755 "$work/service.sh" "$work/action.sh" "$work/bootctl"
rm -f "$out"
(cd "$work" && zip -q -r "$out" module.prop service.sh action.sh customize.sh bootctl)
rm -rf "$work"
echo "$out"
