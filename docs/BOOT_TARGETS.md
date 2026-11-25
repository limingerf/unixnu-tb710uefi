# 启动目标：Fastbootd / Fastboot / Recovery / EDL

本文记录 UEFI 菜单与 CDC 串口命令进入四个启动目标的实现依据。所有代码只做过编译验证，尚未实机验证。

## 目标与触发方式

| 目标 | 菜单项 | CDC 命令 | 触发方式 |
|---|---|---|---|
| A 槽 Fastbootd | Fastbootd（A槽） | `fastbootd` | 先写 misc BCB `boot-fastboot`，成功后再把活动槽切到 A，冷复位 |
| 引导器 Fastboot | Fastboot（引导器） | `fastboot` / `bootloader` | 向 misc 写 BCB `bootonce-bootloader`，只改 BCB、不改 GPT，冷复位 |
| A 槽 Recovery | Recovery（A槽） | `recovery` | 先写 BCB `boot-recovery` + `recovery\n`，成功后再把活动槽切到 A，冷复位 |
| EDL 9008 | EDL 9008 | `edl` / `9008` | 通过 QCOM SCM `TZ_FORCE_DLOAD` 置位下载模式，再冷复位 |

## BCB（misc）

结构取自 Qualcomm `QcomModulePkg/Include/Library/ShutdownServices.h` 与 GBL 的 `AtReboot.h`：

```c
struct RecoveryMessage {
  CHAR8 Command[32];    // offset 0
  CHAR8 Status[32];     // offset 32
  CHAR8 Recovery[768];  // offset 64
};
```

- 写入位置：`misc` 分区起始 LBA，偏移 0，一次读改写 4096 字节。
- `boot-fastboot`：AOSP recovery 解析后进入 fastbootd。
- `boot-recovery`：进入 recovery；`recovery[768]` 放 `recovery\n`。
- `bootonce-bootloader`：ABL 一次性进入 bootloader fastboot。本机 `misc` 中已实测出现过该命令，命令名与本机 ABL 匹配。

Fastbootd 与 Recovery 走的是 A/B 设备的常规路径：ABL 读取活动槽 `boot_a` 里的内核，再配 `recovery_a` 里的 ramdisk。因此动作里必须切到 A 槽；但写入顺序是“BCB 成功后再改 GPT”，避免 BCB 写失败时留下已经切槽、却进不了目标的状态。若改 GPT 失败，会把 BCB 清空回滚。

## EDL

`TZ_FORCE_DLOAD` 依据：

- `scm_sip_interface.h`：`TZ_FORCE_DLOAD_ID`（owner SIP、service BOOT、cmd `0x10`），请求结构 `tz_force_dload_mode_req_t { UINT64 config; UINT64 spare; }`，注释明确 `config` 是写入 `TCSR_BOOT_MISC_DETECT` 的值。
- LK `reset_crashdump()`：调用 `SCM_SVC_BOOT/0x10`，magic 为 `APPS_DLOAD_MAGIC 0x10`。本实现使用同一 magic。
- SM8650 设备树：`qcom,dload-mode = <&tcsr 0x19000>`，TCSR 基址 `0x1FC0000`，即寄存器 `0x1FD9000`（仅供排查，不直接写）。

调用后若 SCM 返回成功，再冷复位；若协议缺失或调用失败，界面会明确显示失败并留在菜单，不会假装已进入 EDL。头文件把该命令标为 deprecated（新方案是 Secure IO），SM8650 上是否仍被 TZ 接受需要实机确认；这是当前唯一可用的直接触发路径，备选是“先进 bootloader，再由主机执行 `fastboot oem edl`”。

## CDC 串口命令

菜单主循环每 10 ms 非阻塞读 CDC（驱动 `Read()` 在缓冲为空时返回 `EFI_TIMEOUT`，不会卡住界面），按 `\r`/`\n` 分行解析：

```
help / ?        命令列表
fastbootd       切 A 槽 + BCB boot-fastboot
fastboot        写 bootonce-bootloader
bootloader      同 fastboot
recovery        切 A 槽 + BCB boot-recovery
edl / 9008      SCM TZ_FORCE_DLOAD
diag            原串口诊断输出
slot            槽位信息
```

注意 USB Device 同一时刻只服务一个客户端；CDC 与 USB 存储模式互斥。

## 待实机确认

1. ABL 是否消费 `bootonce-bootloader`（本机 misc 出现过该命令，但尚未观察一次完整重启）。
2. `boot-fastboot` + `recovery_a` 是否能进入 fastbootd；`boot-recovery` 是否能进入 recovery。
3. SM8650 TZ 是否接受 deprecated `TZ_FORCE_DLOAD`；失败时菜单会保留。
4. 10 项菜单在 2000 px 高度下的行高与触摸命中（已按屏幕高度动态压缩到约 147 px）。

## EDL 的 TWRP 参照

TWRP 的 `TWFunc::Reboot(rb_edl)` 走的是：

1. 若存在 `/sbin/rebootedl.sh` 先执行；
2. 否则 `property_set("sys.powerctl", "reboot,edl")`；
3. 无 property 接口时 `__reboot(..., "edl")`。

在 UEFI 里没有内核的 `sys.powerctl` 路径，对应语义是 QCOM 平台专用复位
`EfiResetPlatformSpecific` + 字符串 `"EDL"`（ABL 的 `RebootDevice(EMERGENCY_DLOAD)` 正是这样）。
但本固件当前链接的是通用 `ArmPsciResetSystemLib`，它会忽略复位数据直接冷复位，
所以这一个回退只有在换用 QCOM `ResetRuntimeDxe` 后才会真正生效。

当前实现只走 SCM `TZ_FORCE_DLOAD`：成功后冷复位；SCM 协议缺失或调用失败时留在菜单并显示错误，
不再调用 `EfiResetPlatformSpecific`。原因是本固件链接的 `ArmPsciResetSystemLib`
把平台专用复位实现成普通 `ResetCold()`，
忽略 `"EDL"` 复位数据；假装调用只会让设备普通重启，用户看不到“未进入 9008”的原因。
