/** @file
  TB710FU 启动槽位 DXE。

  本版不再做“一次性切槽”。原因（已在真机/文档核实）：
    槽位只在 GPT 分区项的 SLOT_ACTIVE 位，misc 里没有 bootloader_control；
    把它切到安卓后本固件不再运行，没有任何东西能把槽位切回来。
  现行设计是“菜单常驻”：安卓开机后由 Android 侧模块把活动槽切回本固件，
  菜单里的“启动安卓”只做一次普通切槽 + 复位。因此本驱动只做开机自检与日志。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>

#include "Library/Tb710fuBootSlotLib.h"

//
// 故意做成非 static 的全局字符串：它必须原样出现在最终 FD 的字节流里，
// 供安卓侧模块用 `grep -a tb710fu-unixnu` 确认“这一槽里装的是本固件”，
// 而不是随便一个 PE 镜像。构建参数 BUILDID_STRING 不一定进二进制，不能依赖它。
//
CHAR8  mTb710fuFirmwareSignature[] = "tb710fu-unixnu";

EFI_STATUS
EFIAPI
InitializeTb710fuSlot (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  TB710FU_SLOT_INFO  Info;
  UINT8              Other;

  DEBUG ((DEBUG_INFO, "Tb710fuSlot: 固件标记 %a\n", mTb710fuFirmwareSignature));

  if (!EFI_ERROR (Tb710fuSlotQuery (&Info, NULL, NULL, NULL))) {
    if (Info.ActiveSlot == TB710FU_SLOT_A) {
      Other = TB710FU_SLOT_B;
    } else if (Info.ActiveSlot == TB710FU_SLOT_B) {
      Other = TB710FU_SLOT_A;
    } else {
      Other = TB710FU_SLOT_UNKNOWN;
    }
    DEBUG ((
      DEBUG_INFO,
      "Tb710fuSlot: 活动槽 %a，另一槽 %a，A/B 分区 %u 个\n",
      (Info.ActiveSlot == TB710FU_SLOT_A) ? "A" : ((Info.ActiveSlot == TB710FU_SLOT_B) ? "B" : "未知"),
      (Other == TB710FU_SLOT_A) ? "A" : ((Other == TB710FU_SLOT_B) ? "B" : "未知"),
      Info.AbPartitionCount
      ));
  } else {
    DEBUG ((DEBUG_WARN, "Tb710fuSlot: 未找到 A/B 分区表（可能还没创建 GPT）\n"));
  }

  return EFI_SUCCESS;
}
