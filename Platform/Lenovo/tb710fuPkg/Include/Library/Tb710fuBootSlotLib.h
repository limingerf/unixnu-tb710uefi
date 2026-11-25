/** @file
  TB710FU A/B 槽位读写库。

  职责：
    1. 在任意 BlockIo 磁盘上定位 GPT（主表 + 备份表），找出带 _a/_b
       后缀的 A/B 分区；
    2. 读取 / 写入 GPT 分区项 Attributes 的 AB_PARTITION_ATTR_SLOT_ACTIVE
       位（bit0），并重算分区项 CRC 与主/备 GPT 头 CRC 后落盘；
    3. 提供“临时切槽”（一次性切槽）记录的存取：把原槽位写进 UEFI 变量，
       下次进入固件时由调用者按需还原；
    4. 提供 misc 分区 BCB 的 bootonce 命令写入（保留给 ABL 侧动作）。

  依据：
    - AOSP hardware/qcom/bootctrl/boot_control.cpp 的 set_active_boot_slot()
      正是改 GPT 分区项属性并重算 CRC，再同时写回主表与备份表；
    - UniXNU-tb710fu 已记录：本机 misc 没有 bootloader_control，
      槽位由 GPT 属性决定，槽 b 连续失败 7 次后 ABL 回槽 a。

  安全边界：
    - 只改 Attributes 的 bit0，不动分区类型/起止 LBA/名称；
    - 写盘前校验两处 CRC，任何不一致直接中止，不写半张表；
    - 默认提供 DryRun，可先只打印将发生的改动。

  版权: SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_BOOT_SLOT_LIB_H_
#define TB710FU_BOOT_SLOT_LIB_H_

#include <Uefi.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DiskIo.h>

#define TB710FU_SLOT_A          0
#define TB710FU_SLOT_B          1
#define TB710FU_SLOT_UNKNOWN    0xFF

typedef struct {
  UINT8     ActiveSlot;        // TB710FU_SLOT_A / _B / _UNKNOWN
  UINT8     SlotCount;         // 通常为 2
  UINTN     AbPartitionCount;  // 找到的 A/B 分区数
  BOOLEAN   HasGpt;            // 该磁盘是否有可解析 GPT
} TB710FU_SLOT_INFO;

typedef struct {
  UINT64    DiskStartLba;      // A/B 分区项所在磁盘的起始 LBA（诊断用）
  UINTN     PartitionCount;
  BOOLEAN   Changed;           // 是否真的需要改动
} TB710FU_SLOT_APPLY_RESULT;

/**
  枚举所有整盘 BlockIo，判断哪一块是带 A/B 分区的系统盘，并读取当前活动槽。

  @param[out] Info            槽位信息。
  @param[out] DiskHandle      承载 A/B 分区的磁盘句柄（可为 NULL）。
  @param[out] BlockIo         该磁盘的 BlockIo（可为 NULL）。
  @param[out] DiskIo          该磁盘的 DiskIo（可为 NULL）。

  @retval EFI_SUCCESS         找到 A/B 分区并给出活动槽。
  @retval EFI_NOT_FOUND       没有找到任何带 A/B 分区的 GPT 磁盘。
**/
/**
  判断 UEFI 固件当前位于哪个槽（依据 boot_a/boot_b 分区内容）。

  @param[out] UefiSlot  TB710FU_SLOT_A / TB710FU_SLOT_B。
  @retval EFI_NOT_FOUND 两个槽都未找到 MZ / _FVH 签名。
**/
/**
  写 Android BCB 命令到 misc 分区（offset 0 的 bootloader_message）。

  @param[in] Command       如 "boot-fastboot" / "boot-recovery" / "bootonce-bootloader"。
  @param[in] RecoveryArgs  可空；写入 recovery[768]，如 "recovery\n"。
**/
EFI_STATUS
EFIAPI
Tb710fuBootSlotWriteBcb (
  IN CONST CHAR8  *Command,
  IN CONST CHAR8  *RecoveryArgs OPTIONAL
  );

EFI_STATUS
EFIAPI
Tb710fuSlotDetectUefiSlot (
  OUT UINT8  *UefiSlot
  );

EFI_STATUS
EFIAPI
Tb710fuSlotQuery (
  OUT TB710FU_SLOT_INFO        *Info,
  OUT EFI_HANDLE               *DiskHandle OPTIONAL,
  OUT EFI_BLOCK_IO_PROTOCOL    **BlockIo OPTIONAL,
  OUT EFI_DISK_IO_PROTOCOL     **DiskIo OPTIONAL
  );

/**
  切换活动槽：目标槽所有 A/B 分区置 SLOT_ACTIVE，另一槽清除该位，
  重算分区项 CRC 与主/备 GPT 头 CRC 并写回。

  @param[in]  TargetSlot      目标槽（TB710FU_SLOT_A / _B）。
  @param[in]  DryRun          TRUE 时只统计不写盘。

  @retval EFI_SUCCESS         成功（或 DryRun 完成）。
  @retval EFI_NOT_FOUND       找不到可切换的 A/B 分区。
  @retval EFI_WRITE_PROTECTED 磁盘只读。
  @retval EFI_ABORTED         GPT 结构校验失败，为避免写坏已中止。
**/
EFI_STATUS
EFIAPI
Tb710fuSlotSetActive (
  IN  UINT8                  TargetSlot,
  IN  BOOLEAN                DryRun,
  OUT TB710FU_SLOT_APPLY_RESULT *Result OPTIONAL
  );

/**
  记录一次性切槽：目标槽 + 原槽位。

  @retval EFI_SUCCESS  记录成功。
**/
EFI_STATUS
EFIAPI
Tb710fuSlotSaveOneShot (
  IN UINT8 TargetSlot,
  IN UINT8 PreviousSlot
  );

/**
  读取一次性切槽记录。未设置时返回 EFI_NOT_FOUND。
**/
EFI_STATUS
EFIAPI
Tb710fuSlotLoadOneShot (
  OUT UINT8 *TargetSlot,
  OUT UINT8 *PreviousSlot
  );

/**
  清除一次性切槽记录。
**/
EFI_STATUS
EFIAPI
Tb710fuSlotClearOneShot (
  VOID
  );

/**
  在启动早期消费一次性切槽记录（两阶段状态机）。

  记录设计：
    TBSLOT1 <目标> <原槽> —— 菜单刚登记，尚未写 GPT
    TBSLOT2 <原槽> 0      —— 已写进 GPT，等待下一次启动还原

  本函数在 DXE 早期、BDS 之前调用一次：
    - 遇到 TBSLOT1：把活动槽改为目标槽，然后改写为 TBSLOT2；
    - 遇到 TBSLOT2：把活动槽还原，并删除记录。

  @retval EFI_SUCCESS   处理完成（含“本次没有记录”）。
  @retval EFI_NOT_FOUND 没有待处理的记录。
**/
EFI_STATUS
EFIAPI
Tb710fuSlotOneShotConsume (
  VOID
  );

/**
  把槽位号转成可打印名称（"A"/"B"/"未知"）。
**/
CONST CHAR16 *
EFIAPI
Tb710fuSlotName (
  IN UINT8 Slot
  );

#endif // TB710FU_BOOT_SLOT_LIB_H_
