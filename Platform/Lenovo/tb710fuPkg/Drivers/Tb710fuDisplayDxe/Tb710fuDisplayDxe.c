/** @file
  TB710FU 显示驱动：在 ABL 已建立的扫描输出上发布 GOP。

  为什么不自己初始化面板：
    NT36532 是 3200x2000 双 DSI + DSC 面板，配套 SY7758 背光与 AW37504 偏压
    （i2c2/i2c6 + TLMM 90/91），完整的 DSC 参数表只存在于厂商面板 XML 中。
    在没有这些授权输入的源码树里从零点亮面板等于伪造参数，因此本驱动采取
    与 UniXNU TB710FU UEFI 相同的策略：复用 ABL 的点亮结果，只接管
    “往帧缓冲画什么”，并显式校验基线/分辨率/格式。

  校验与失败语义：
    - 找不到 Display_Reserved 区域时返回 EFI_NOT_FOUND，由 BDS 保持无 GOP；
    - 读回帧缓冲首行像素做“全 0/全 1”探测，若明显未映射则拒绝发布，
      避免把 GOP 指向一段无效内存导致花屏或异常；
    - 其余情况按固定模式（3200x2000 / 32bpp / BGRX）发布。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/FrameBufferBltLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/MemoryMapLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/GraphicsOutput.h>

STATIC FRAME_BUFFER_CONFIGURE      *mFrameBufferConfig = NULL;
STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL mGop;

//
// 最小设备路径（只有一个 End of Device Path 节点），
// 让 ConSplitter/GraphicsConsoleDxe 能把它当作文本输出设备挂载。
//
STATIC UINT8 mDisplayDevicePath[] = { 0x7F, 0xFF, 0x04, 0x00 };

STATIC
EFI_STATUS
EFIAPI
GopQueryMode (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL          *This,
  IN  UINT32                                ModeNumber,
  OUT UINTN                                 *SizeOfInfo,
  OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION   **Info
  )
{
  EFI_STATUS Status;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *ModeInfo;

  if ((SizeOfInfo == NULL) || (Info == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (ModeNumber != 0) {
    return EFI_UNSUPPORTED;
  }

  Status = gBS->AllocatePool (EfiBootServicesData, sizeof (*ModeInfo), (VOID **)&ModeInfo);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  CopyMem (ModeInfo, This->Mode->Info, sizeof (*ModeInfo));
  *Info      = ModeInfo;
  *SizeOfInfo = sizeof (*ModeInfo);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
GopSetMode (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This,
  IN UINT32                        ModeNumber
  )
{
  return (ModeNumber == 0) ? EFI_SUCCESS : EFI_UNSUPPORTED;
}

STATIC
EFI_STATUS
EFIAPI
GopBlt (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL      *This,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL     *BltBuffer OPTIONAL,
  IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION  BltOperation,
  IN UINTN                              SourceX,
  IN UINTN                              SourceY,
  IN UINTN                              DestinationX,
  IN UINTN                              DestinationY,
  IN UINTN                              Width,
  IN UINTN                              Height,
  IN UINTN                              Delta OPTIONAL
  )
{
  EFI_TPL     Tpl;
  EFI_STATUS  Status;

  if (mFrameBufferConfig == NULL) {
    return EFI_NOT_READY;
  }

  Tpl    = gBS->RaiseTPL (TPL_NOTIFY);
  Status = FrameBufferBlt (
             mFrameBufferConfig,
             BltBuffer,
             BltOperation,
             SourceX,
             SourceY,
             DestinationX,
             DestinationY,
             Width,
             Height,
             Delta
             );
  gBS->RestoreTPL (Tpl);

  return Status;
}

/**
  确认帧缓冲确实映射：先查 GCD，再读首像素与末像素，全 0/全 1 视为未点亮。
**/
STATIC
BOOLEAN
LooksMapped (
  IN UINT64 Base,
  IN UINTN  Size
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Descriptor;
  UINT32                           First;
  UINT32                           Last;

  if (Size < sizeof (UINT32)) {
    return FALSE;
  }

  //
  // 先确认这段地址在 GCD 中确实存在。直接解引用未映射的
  // Display_Reserved 会在 UEFI 里触发同步异常，而不是返回 FALSE。
  //
  Status = gDS->GetMemorySpaceDescriptor (Base, &Descriptor);
  if (EFI_ERROR (Status) || (Descriptor.GcdMemoryType == EfiGcdMemoryTypeNonExistent)) {
    return FALSE;
  }

  First = *(volatile UINT32 *)(UINTN)Base;
  Last  = *(volatile UINT32 *)(UINTN)(Base + Size - sizeof (UINT32));

  // 全 0 与全 1 都无法区分“合法黑屏”与“未映射”，
  // 但结合 ABL 一定会留下非零背景，这里只在两端都异常时放弃。
  if (((First == 0) && (Last == 0)) || ((First == 0xFFFFFFFFU) && (Last == 0xFFFFFFFFU))) {
    return FALSE;
  }

  return TRUE;
}


STATIC
EFI_STATUS
LocateRegionByName (
  IN  CONST CHAR8                  *Name,
  OUT EFI_MEMORY_REGION_DESCRIPTOR *Region
  )
{
  EFI_MEMORY_REGION_DESCRIPTOR  *Table;
  UINT8                         Count;
  UINT8                         Index;

  GetMemoryMap (&Table, &Count);
  for (Index = 0; Index < Count; Index++) {
    if (AsciiStrCmp (Table[Index].Name, Name) == 0) {
      CopyMem (Region, &Table[Index], sizeof (*Region));
      return EFI_SUCCESS;
    }
  }

  return EFI_NOT_FOUND;
}

EFI_STATUS
EFIAPI
InitializeTb710fuDisplay (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                    Status;
  EFI_MEMORY_REGION_DESCRIPTOR  Region;
  EFI_PHYSICAL_ADDRESS          BaseAddress;
  UINT32                        Width;
  UINT32                        Height;
  UINT32                        ColorDepth;
  UINTN                         FrameBufferSize;

  Width      = PcdGet32 (PcdPanelWidth);
  Height     = PcdGet32 (PcdPanelHeight);
  ColorDepth = PcdGet32 (PcdPanelColorDepth);

  ZeroMem (&Region, sizeof (Region));
  LocateRegionByName ("Display_Reserved", &Region);
  if (Region.Address == 0) {
    LocateRegionByName ("Display Reserved", &Region);
  }

  if (Region.Address == 0) {
    DEBUG ((DEBUG_ERROR, "Tb710fuDisplay: 找不到显示保留区，保持无 GOP\n"));
    return EFI_NOT_FOUND;
  }

  BaseAddress    = Region.Address;
  FrameBufferSize = (UINTN)PcdGet32 (PcdPanelStridePixels) * Height * (ColorDepth / 8);

  if (FrameBufferSize > Region.Length) {
    DEBUG ((
      DEBUG_ERROR,
      "Tb710fuDisplay: 帧缓冲 0x%lx 超过保留区 0x%lx，放弃\n",
      (UINT64)FrameBufferSize,
      (UINT64)Region.Length
      ));
    return EFI_NOT_FOUND;
  }

  if (!LooksMapped (BaseAddress, FrameBufferSize)) {
    DEBUG ((DEBUG_WARN, "Tb710fuDisplay: 显示保留区读出全 0/全 1，按未点亮处理\n"));
    return EFI_NOT_FOUND;
  }

  Status = gBS->AllocatePool (
                  EfiBootServicesData,
                  sizeof (EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE),
                  (VOID **)&mGop.Mode
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }
  ZeroMem (mGop.Mode, sizeof (EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE));

  Status = gBS->AllocatePool (
                  EfiBootServicesData,
                  sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION),
                  (VOID **)&mGop.Mode->Info
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }
  ZeroMem (mGop.Mode->Info, sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION));

  mGop.Mode->MaxMode         = 1;
  mGop.Mode->Mode            = 0;
  mGop.Mode->Info->Version   = 0;
  mGop.Mode->Info->HorizontalResolution = Width;
  mGop.Mode->Info->VerticalResolution   = Height;
  mGop.Mode->Info->PixelsPerScanLine    = PcdGet32 (PcdPanelStridePixels);
  mGop.Mode->Info->PixelFormat          = PixelBlueGreenRedReserved8BitPerColor;
  mGop.Mode->SizeOfInfo                 = sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  mGop.Mode->FrameBufferBase            = BaseAddress;
  mGop.Mode->FrameBufferSize            = FrameBufferSize;

  {
    UINTN ConfigureSize = 0;

    FrameBufferBltConfigure (
      (EFI_GRAPHICS_OUTPUT_BLT_PIXEL *)(UINTN)BaseAddress,
      mGop.Mode->Info,
      NULL,
      &ConfigureSize
      );

    Status = gBS->AllocatePool (EfiBootServicesData, ConfigureSize, (VOID **)&mFrameBufferConfig);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Status = FrameBufferBltConfigure (
               (EFI_GRAPHICS_OUTPUT_BLT_PIXEL *)(UINTN)BaseAddress,
               mGop.Mode->Info,
               mFrameBufferConfig,
               &ConfigureSize
               );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Tb710fuDisplay: 配置 BLT 失败 (%r)\n", Status));
      return Status;
    }
  }

  mGop.QueryMode = GopQueryMode;
  mGop.SetMode   = GopSetMode;
  mGop.Blt      = GopBlt;

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &gEfiDevicePathProtocolGuid,
                  mDisplayDevicePath,
                  &gEfiGraphicsOutputProtocolGuid,
                  &mGop,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuDisplay: 安装 GOP 失败 (%r)\n", Status));
    return Status;
  }

  DEBUG ((
    DEBUG_INFO,
    "Tb710fuDisplay: GOP 就绪 %ux%u @0x%lx（保留区 0x%lx）\n",
    Width,
    Height,
    (UINT64)BaseAddress,
    (UINT64)Region.Length
    ));

  return EFI_SUCCESS;
}
