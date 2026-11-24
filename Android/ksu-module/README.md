# UniXNU TB710FU 槽位驻留模块（Android / KernelSU·Magisk）

让 A/B 双系统形成闭环：**安卓里任何重启都进 UEFI 菜单，UEFI 菜单里点“启动安卓”回安卓。**

## 为什么这么做

这台机器的槽位只认 GPT 分区项的 `SLOT_ACTIVE` 位，`misc` 里没有 `bootloader_control`，
ABL 的回退只在“连续启动失败”时触发；“只启动一次”的语义既没有 BCB 可用，也不能靠
固件自己还原（切到安卓后固件不再运行）。所以不追求“一次性”，改成**两个方向的普通切槽，
各自在合适的时机执行**——不依赖任何重试计数：

```
Android 开机完成 ──(本模块)──> set-active = UEFI 槽
        ▲                              │
        │                              ▼ 任何重启
   UEFI 菜单“启动安卓” ────────> UEFI 菜单
        (固件 set-active = 安卓槽 + 复位)
```

- 安卓正常重启、崩溃重启、长按电源重启，都会回到菜单；
- 菜单里选“启动安卓”再重新进入安卓，模块开机后又把回程票挂好；
- 禁用本模块后，系统退回普通单系统行为，槽位保持不动。

## 安装

1. 从 TWRP/OrangeFox 里取一份 `bootctl`（`/system/bin/bootctl`），或从任意同代
   AOSP 设备的 recovery ramdisk 里取。
2. `./build.sh /path/to/bootctl` 生成 zip，用 KernelSU / Magisk 安装。
3. 重启一次，`/data/local/tmp/unixnu_slotarm.log` 里应能看到切换记录。

## 安全阀

- 切换前会校验目标槽，三条命中任一即认为“是本项目固件”：

  - 原始 FD：偏移 40 处是 FV 头签名 `_FVH`；
  - 若烧录时套了 PE 包装：首字节是 `MZ`；
  - 前 8 MiB 能搜到 ASCII 标记 `tb710fu-unixnu`（`Tb710fuSlotDxe` 里的全局字符串）。
  都不满足就不切，避免把活动槽指到一个空分区或安卓内核上。

- 关闭开关：`touch /data/adb/unixnu_dualboot/disabled`，或点一次模块 Action。
- 出问题时的兜底：`fastboot --set-active=<原槽>`，或音量上+电源进 fastboot。

## 已知前提

- Android 必须从**另一个槽**启动（本模块不负责把安卓搬槽）。
- `bootctl` 需要 root 才能访问 boot HAL；本模块以 KernelSU/Magisk 的 root 身份运行。
- 首次使用前建议先手动验证一次：在安卓里执行 `bootctl get-current-slot` 和
  `bootctl set-active-boot-slot 1`，确认 HAL 可用、回读正确。
