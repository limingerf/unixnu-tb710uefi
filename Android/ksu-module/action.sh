#!/system/bin/sh
# KernelSU/Magisk 模块 Action：开启/关闭“重启进 UEFI 菜单”的自动驻留。
#
#   当前启用 -> 点一下 = 关闭（写 disabled 标志），系统回到普通单系统行为
#   当前关闭 -> 点一下 = 启用，并立刻把活动槽指向 UEFI 槽
#
# 详细状态与日志：/data/local/tmp/unixnu_slotarm.log

MODDIR=${0%/*}
LOG=/data/local/tmp/unixnu_slotarm.log
FLAG_DIR=/data/adb/unixnu_dualboot
DISABLE=$FLAG_DIR/disabled
BOOTCTL=$MODDIR/bootctl
MARKER=tb710fu-unixnu

log() { echo "$(date '+%m-%d %H:%M:%S') $*" >>"$LOG"; }

get_active_slot() {
  if [ -x "$BOOTCTL" ]; then
    slot=$("$BOOTCTL" get-current-slot 2>/dev/null) && [ -n "$slot" ] && { echo "$slot"; return 0; }
  fi
  if command -v service >/dev/null 2>&1; then
    out=$(service call android.hardware.boot.IBootControl/default 1 2>/dev/null) || return 1
    set -- $out
    [ "$3" = "00000000" ] || return 1
    case "$4" in
      00000000) echo 0; return 0 ;;
      00000001) echo 1; return 0 ;;
    esac
  fi
  return 1
}

set_active_slot() {
  if [ -x "$BOOTCTL" ] && "$BOOTCTL" get-current-slot >/dev/null 2>&1; then
    "$BOOTCTL" set-active-boot-slot "$1"
    return $?
  fi
  if command -v service >/dev/null 2>&1; then
    out=$(service call android.hardware.boot.IBootControl/default 9 i32 "$1" 2>/dev/null) || return 1
    set -- $out
    [ "$3" = "00000000" ]
    return $?
  fi
  return 1
}

mkdir -p "$FLAG_DIR" 2>/dev/null

CUR=$(getprop ro.boot.slot_suffix)
case "$CUR" in
  _a) TARGET=1; UEFI=_b ;;
  _b) TARGET=0; UEFI=_a ;;
  *)  echo "! 无法识别当前槽位 ($CUR)"; exit 1 ;;
esac

if [ -f "$DISABLE" ]; then
  rm -f "$DISABLE"
  echo "- 已启用槽位驻留"
else
  touch "$DISABLE"
  echo "- 已关闭槽位驻留（重启将停留在当前系统）"
  echo "  重新开启：再点一次 Action"
  exit 0
fi

PART=/dev/block/by-name/boot$UEFI
[ -e "$PART" ] || { echo "! 找不到 $PART"; exit 1; }
SIG=0
dd if="$PART" bs=1 skip=40 count=4 2>/dev/null | grep -q '_FVH' && SIG=1
head -c 2 "$PART" 2>/dev/null | grep -q 'MZ' && SIG=1
dd if="$PART" bs=1048576 count=8 2>/dev/null | grep -aq "$MARKER" && SIG=1
if [ "$SIG" = 0 ] && head -c 8 "$PART" 2>/dev/null | grep -q 'ANDROID!'; then
  dd if="$PART" bs=4096 skip=1 count=1024 2>/dev/null | gzip -dc 2>/dev/null | grep -aq '_FVH' && SIG=1
fi
[ "$SIG" = 1 ] || { echo "! $PART 既不是 FV/PE 也不是含 UEFI 的 boot.img，判定不是本项目的 UniXNU 固件"; exit 1; }

echo "- 当前槽位 $CUR，UEFI 槽 $UEFI"
if set_active_slot "$TARGET"; then
  CHK=$(get_active_slot 2>/dev/null)
  if [ "$CHK" = "$TARGET" ]; then
    log "action: set-active-boot-slot $TARGET 成功"
    echo "- 已指向 UEFI 槽，重启即进入菜单"
    echo "- 日志：$LOG"
  else
    log "action: 写入后回读 '$CHK'，预期 $TARGET"
    echo "! 写入后回读为 '$CHK'，与预期不符（HAL 可能不支持）"
    exit 1
  fi
else
  log "action: set-active-boot-slot $TARGET 失败"
  echo "! 切换失败，未改变现有槽位"
  exit 1
fi
