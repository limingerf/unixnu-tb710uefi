#!/system/bin/sh
# UniXNU TB710FU：安卓开机后把活动槽指向 UEFI 槽。
#
# 设计（与 UEFI 菜单配合，双向都靠普通“永久切槽”，不依赖 ABL 的重试/回退语义）：
#   Android 开机 -> 本脚本 set-active = UEFI 槽 -> 任何重启都进 UEFI 菜单
#   UEFI 菜单选“启动安卓” -> 固件 set-active = 安卓槽并复位 -> 进 Android
#   本脚本在 Android 启动后再次把活动槽指回 UEFI 槽，形成闭环
#
# 安全措施：
#   * 只有确认 UEFI 槽里确实是本项目的镜像（PE 头 MZ + FD 内标记串）才切
#   * 关闭开关：/data/adb/unixnu_dualboot/disabled 存在时不切
#   * 记录日志到 /data/local/tmp/unixnu_slotarm.log，失败不改变现状

MODDIR=${0%/*}
LOG=/data/local/tmp/unixnu_slotarm.log
MARKER=tb710fu-unixnu
FLAG_DIR=/data/adb/unixnu_dualboot
DISABLE=$FLAG_DIR/disabled
BOOTCTL=$MODDIR/bootctl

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

# 等待开机完成（最多 180 秒），避免和 OTA/首次启动的槽位写入打架
i=0
while [ "$(getprop sys.boot_completed)" != "1" ]; do
  i=$((i + 1))
  [ $i -gt 90 ] && { log "boot_completed 超时，放弃本次"; exit 0; }
  sleep 2
done

# 再等 20 秒，让系统服务与 bootctl HAL 就绪
sleep 20

[ -f "$DISABLE" ] && { log "disabled 标志存在，跳过"; exit 0; }

CUR=$(getprop ro.boot.slot_suffix)
case "$CUR" in
  _a) TARGET=1; UEFI=_b ;;
  _b) TARGET=0; UEFI=_a ;;
  *)  log "无法识别当前槽位 '$CUR'，跳过"; exit 0 ;;
esac

PART=/dev/block/by-name/boot$UEFI
[ -e "$PART" ] || { log "找不到 $PART，跳过"; exit 0; }

# 校验“这一槽里确实是本项目的 UEFI 固件”，四种形态任一命中即可：
#   1) 原始 FD：FV 头签名 "_FVH" 固定在偏移 40；
#   2) 若烧录时套了 PE 包装，则首字节是 "MZ"；
#   3) 能搜到 ASCII 标记串（若该次构建把它放进了未压缩区）；
#   4) Android boot.img 包装的 gzip 压缩 FD（偏移 0 为 "ANDROID!"，偏移 4096 gzip 解压后含 "_FVH"）。
SIG=0
dd if="$PART" bs=1 skip=40 count=4 2>/dev/null | grep -q '_FVH' && SIG=1
head -c 2 "$PART" 2>/dev/null | grep -q 'MZ' && SIG=1
dd if="$PART" bs=1048576 count=8 2>/dev/null | grep -aq "$MARKER" && SIG=1
if [ "$SIG" = 0 ] && head -c 8 "$PART" 2>/dev/null | grep -q 'ANDROID!'; then
  dd if="$PART" bs=4096 skip=1 count=1024 2>/dev/null | gzip -dc 2>/dev/null | grep -aq '_FVH' && SIG=1
fi
[ "$SIG" = 1 ] || { log "$PART 既不是 FV/PE 也不是含 UEFI 的 boot.img，判定不是 UniXNU 固件，跳过"; exit 0; }

# 已经指向 UEFI 槽就不用重复写
NOW=$(get_active_slot 2>/dev/null) || { log "无法访问 bootctl 或 AIDL IBootControl HAL，跳过"; exit 0; }
[ "$NOW" = "$TARGET" ] && { log "活动槽已是 $TARGET，无需处理"; exit 0; }

log "切换活动槽：$CUR -> $UEFI (slot $TARGET)"
if set_active_slot "$TARGET"; then
  CHK=$(get_active_slot 2>/dev/null)
  if [ "$CHK" = "$TARGET" ]; then
    log "完成，下次重启进入 UEFI 菜单"
  else
    log "写入后回读为 '$CHK'，与预期不符（可能 HAL 不支持）"
  fi
else
  log "bootctl set-active-boot-slot $TARGET 失败，保持原状"
fi
exit 0
