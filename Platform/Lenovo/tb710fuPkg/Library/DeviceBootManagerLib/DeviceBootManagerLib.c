/** @file
  TB710FU DeviceBootManagerLib：
  开机后直接启动唯一中文启动菜单 Tb710fuMenu，已彻底移除原版英文 BootManagerMenuApp。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/DeviceBootManagerLib.h>
#include <Library/RfsProtectionLib.h>
#include <Protocol/FirmwareVolume2.h>

STATIC CONST EFI_GUID  mTb710fuMenuGuid = {
  0xEE5BC2DC, 0x67F2, 0x4D95, { 0xB1, 0xD5, 0xF8, 0x1B, 0x20, 0x39, 0xD1, 0x1D }
};

STATIC
VOID
EFIAPI
DummyNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  return;
}

STATIC
EFI_STATUS
LaunchTb710fuMenu (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *FvHandles;
  UINTN                            FvCount;
  UINTN                            Index;
  EFI_DEVICE_PATH_PROTOCOL         *FvDp;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH  FileNode;
  EFI_DEVICE_PATH_PROTOCOL         *FullDp;
  EFI_HANDLE                       AppHandle;

  FvHandles = NULL;
  FvCount   = 0;
  Status    = gBS->LocateHandleBuffer (
                     ByProtocol,
                     &gEfiFirmwareVolume2ProtocolGuid,
                     NULL,
                     &FvCount,
                     &FvHandles
                     );
  if (EFI_ERROR (Status) || (FvCount == 0)) {
    return EFI_NOT_FOUND;
  }

  FileNode.Header.Type    = MEDIA_DEVICE_PATH;
  FileNode.Header.SubType = MEDIA_PIWG_FW_FILE_DP;
  SetDevicePathNodeLength (&FileNode.Header, sizeof (FileNode));
  CopyGuid (&FileNode.FvFileName, &mTb710fuMenuGuid);
  Status = EFI_NOT_FOUND;

  for (Index = 0; Index < FvCount; Index++) {
    FvDp = DevicePathFromHandle (FvHandles[Index]);
    if (FvDp == NULL) {
      continue;
    }
    FullDp = AppendDevicePathNode (FvDp, (EFI_DEVICE_PATH_PROTOCOL *)&FileNode);
    if (FullDp == NULL) {
      continue;
    }
    AppHandle = NULL;
    Status    = gBS->LoadImage (FALSE, gImageHandle, FullDp, NULL, 0, &AppHandle);
    FreePool (FullDp);
    if (!EFI_ERROR (Status) && (AppHandle != NULL)) {
      Status = gBS->StartImage (AppHandle, NULL, NULL);
      break;
    }
  }

  FreePool (FvHandles);
  return Status;
}

EFI_HANDLE
EFIAPI
DeviceBootManagerBeforeConsole (
  OUT EFI_DEVICE_PATH_PROTOCOL   **DevicePath,
  OUT BDS_CONSOLE_CONNECT_ENTRY  **PlatformConsoles
  )
{
  return NULL;
}

EFI_DEVICE_PATH_PROTOCOL **
EFIAPI
DeviceBootManagerAfterConsole (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   InitEvent;

  // 触发 SD 卡初始化事件（与 QcomPkg 保持一致）
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  DummyNotify,
                  NULL,
                  &gSdCardInitGuid,
                  &InitEvent
                  );
  if (!EFI_ERROR (Status)) {
    gBS->SignalEvent (InitEvent);
    gBS->CloseEvent (InitEvent);
  }

  // 直接启动唯一中文菜单 Tb710fuMenu，不再调用原版英文 BootManagerMenuApp
  DEBUG ((DEBUG_INFO, "Tb710fuBds: 启动中文菜单 Tb710fuMenu\n"));
  Status = LaunchTb710fuMenu ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuBds: 启动中文菜单失败 (%r)，直接继续默认启动项\n", Status));
  }

  return NULL;
}

EFI_DEVICE_PATH_PROTOCOL **
EFIAPI
DeviceBootManagerOnDemandConInConnect (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   InitEvent;

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  DummyNotify,
                  NULL,
                  &gUsbControllerInitGuid,
                  &InitEvent
                  );
  if (!EFI_ERROR (Status)) {
    gBS->SignalEvent (InitEvent);
    gBS->CloseEvent (InitEvent);
  }

  return NULL;
}

VOID
EFIAPI
DeviceBootManagerProcessBootCompletion (
  OUT EFI_BOOT_MANAGER_LOAD_OPTION  *BootOption
  )
{
  return;
}

EFI_STATUS
EFIAPI
DeviceBootManagerPriorityBoot (
  IN OUT EFI_BOOT_MANAGER_LOAD_OPTION  *BootOption
  )
{
  return EFI_SUCCESS;
}

VOID
EFIAPI
DeviceBootManagerUnableToBoot (
  VOID
  )
{
  return;
}

VOID
EFIAPI
DeviceBootManagerBdsEntry (
  VOID
  )
{
  return;
}
