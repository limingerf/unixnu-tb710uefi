# KernelSU/Magisk 安装钩子：zip 不保留权限位，这里补上
set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/action.sh"  0 0 0755
[ -f "$MODPATH/bootctl" ] && set_perm "$MODPATH/bootctl" 0 0 0755
mkdir -p /data/adb/unixnu_dualboot 2>/dev/null
