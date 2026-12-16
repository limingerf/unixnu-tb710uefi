/** @file
  TB710FU 触控 DXE（Novatek NT36532，TLMM GPIO Bit-Bang SPI4 + 运行时固件加载）。

  TB710FU 实机（SM8650Q-AB）的 QUP1 SE4 硬件禁用 FIFO（IF_DISABLE），
  因此采用与 macOS Tb710fuInputProbe.cpp 一致的 TLMM GPIO 48..51 Bit-Bang SPI Mode 0：
    - GPIO 48 = MISO（输入）
    - GPIO 49 = MOSI（输出）
    - GPIO 50 = CLK（输出，空闲低）
    - GPIO 51 = CS（输出，空闲高）
    - GPIO 162 = TS_IRQ（输入上拉）

  NT36532 为无 Flash 触控芯片，冷启时 SRAM 无固件；本驱动在首次探测时若发现
  尚未加载固件，会优先从 SimpleFileSystem（例如 vendor_boot 的 UNIXNULZ 卷）
  读取 \EFI\UniXNU\firmware\Touch\novatek_nt36532_fw.bin，若卷上未提供则自动
  回退到 UEFI FV 内置的 novatek_nt36532_fw.bin（gTb710fuTouchFirmwareFileGuid）
  并按官方无 Flash 协议下发至芯片 SRAM。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>

#include <Protocol/FirmwareVolume2.h>
#include <Protocol/SimpleFileSystem.h>

#include "Protocol/Tb710fuTouch.h"

#define TLMM_GPIO_STRIDE          0x1000U
#define GPIO_SPI_MISO             48U
#define GPIO_SPI_MOSI             49U
#define GPIO_SPI_CLK              50U
#define GPIO_SPI_CS               51U

#define NVT_EVENT_BUF_SINGLE      0x125800U
#define NVT_EVENT_BUF_CASCADE     0x11C400U
#define NVT_BOOT_RDY              0x1FB50DU
#define NVT_TX_AUTO_COPY_EN       0x1FC925U
#define NVT_ILM_DES               0x1FB528U
#define NVT_ILM_LENGTH            0x1FB518U
#define NVT_DLM_DES               0x1FB52CU
#define NVT_DLM_LENGTH            0x1FB530U
#define NVT_G_ILM_CHECKSUM        0x1FB500U
#define NVT_G_DLM_CHECKSUM        0x1FB504U
#define NVT_ENB_CASC_ADDR         0x1FB12CU
#define NVT_CHIP_VER_TRIM_ADDR    0x1FB104U
#define NVT_SWRST_SIF_ADDR        0x1FB43EU
#define NVT_ENG_RST_ADDR          0x7FFF80U

#define NVT_EVENT_HOST_CMD        0x50U
#define NVT_EVENT_RESET_COMP      0x60U
#define NVT_EVENT_FWINFO          0x78U
#define NVT_HOST_CMD_FW_CRC       0xAEU
#define NVT_RESET_STATE_INIT      0xA0U
#define NVT_RESET_STATE_MAX       0xAFU

#define NVT_RECORD_SIZE           6U
#define NVT_MAX_POINTS            10U
#define NVT_REPORT_BYTES          (NVT_MAX_POINTS * NVT_RECORD_SIZE)
#define NVT_MAX_PARTITIONS        64U
#define NVT_BULK_CHUNK            2048U
#define NVT_FW_MIN_BYTES          (32U * 1024U)
#define NVT_FW_MAX_BYTES          (512U * 1024U)

typedef struct {
  UINT32  BinAddr;
  UINT32  SramAddr;
  UINT32  Size;
  UINT32  Crc;
} NVT_DL_PART;

STATIC TB710FU_TOUCH_PROTOCOL  mTouchProtocol;
STATIC UINTN                   mTlmmBase;
STATIC UINT32                  mEventBuf = NVT_EVENT_BUF_CASCADE;
STATIC BOOLEAN                 mControllerReady;
STATIC UINTN                   mInitAttempts;
STATIC UINTN                   mInitCooldown;
STATIC CHAR16                  mTouchStatus[48] = L"待检测";

//
// ------------------------- TLMM GPIO Bit-Bang SPI Mode 0 -------------------------
//
STATIC
VOID
GpioSpiHalfPeriod (
  VOID
  )
{
  UINT64  Start;
  UINT64  Now;

  __asm__ volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (Start));
  do {
    __asm__ volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (Now));
  } while ((Now - Start) < 6ULL);
}

STATIC
VOID
GpioSpiWritePin (
  IN UINT32   PinOffset,
  IN BOOLEAN  High
  )
{
  MmioWrite32 (mTlmmBase + (GPIO_SPI_MISO + PinOffset) * TLMM_GPIO_STRIDE + 4U, High ? 2U : 0U);
}

STATIC
VOID
GpioSpiSetupPins (
  VOID
  )
{
  UINT32  OutCfg;
  UINT32  IrqGpio;
  UINTN   IrqAddr;
  UINT32  IrqCfg;

  // MISO(48)=输入 6mA; MOSI(49)/CLK(50)/CS(51)=输出 6mA, CS 空闲高
  MmioWrite32 (mTlmmBase + GPIO_SPI_MISO * TLMM_GPIO_STRIDE, (2U << 6));
  GpioSpiWritePin (3U, TRUE);
  GpioSpiWritePin (2U, FALSE);
  GpioSpiWritePin (1U, FALSE);

  OutCfg = (2U << 6) | (1U << 9);
  MmioWrite32 (mTlmmBase + GPIO_SPI_CS * TLMM_GPIO_STRIDE, OutCfg);
  MmioWrite32 (mTlmmBase + GPIO_SPI_CLK * TLMM_GPIO_STRIDE, OutCfg);
  MmioWrite32 (mTlmmBase + GPIO_SPI_MOSI * TLMM_GPIO_STRIDE, OutCfg);

  // TS_IRQ（GPIO 162）设为输入上拉，避免低有效中断被下拉钳死
  IrqGpio = PcdGet16 (PcdTouchIrqGpio);
  if (IrqGpio != 0) {
    IrqAddr = mTlmmBase + IrqGpio * TLMM_GPIO_STRIDE;
    IrqCfg  = MmioRead32 (IrqAddr);
    IrqCfg  = (IrqCfg & ~(3U | (15U << 2) | (7U << 6) | (1U << 9))) | 3U | (3U << 6);
    MmioWrite32 (IrqAddr, IrqCfg);
  }
}

STATIC
EFI_STATUS
GpioSpiXfer (
  IN  CONST UINT8  *Tx,
  OUT UINT8        *Rx OPTIONAL,
  IN  UINTN        Len
  )
{
  UINTN   Idx;
  UINT32  Bit;
  UINTN   MisoIo;

  if ((Tx == NULL) || (Len == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  MisoIo = mTlmmBase + GPIO_SPI_MISO * TLMM_GPIO_STRIDE + 4U;

  GpioSpiWritePin (3U, FALSE);
  MicroSecondDelay (1);

  for (Idx = 0; Idx < Len; Idx++) {
    UINT8  OutByte = Tx[Idx];
    UINT8  InByte  = 0;

    for (Bit = 0; Bit < 8U; Bit++) {
      GpioSpiWritePin (1U, (OutByte & (0x80U >> Bit)) != 0U);
      GpioSpiHalfPeriod ();
      GpioSpiWritePin (2U, TRUE);
      GpioSpiHalfPeriod ();
      if (Rx != NULL) {
        InByte = (UINT8)((InByte << 1) | (MmioRead32 (MisoIo) & 1U));
      }
      GpioSpiWritePin (2U, FALSE);
    }

    if (Rx != NULL) {
      Rx[Idx] = InByte;
    }
  }

  MicroSecondDelay (1);
  GpioSpiWritePin (3U, TRUE);
  MicroSecondDelay (1);
  return EFI_SUCCESS;
}

//
// ------------------------- NT36532 协议 -------------------------
//
STATIC
EFI_STATUS
NvtSetPage (
  IN UINT32  Address
  )
{
  UINT8  Cmd[3];

  Cmd[0] = 0xFFU;
  Cmd[1] = (UINT8)((Address >> 15) & 0xFFU);
  Cmd[2] = (UINT8)((Address >> 7) & 0xFFU);
  return GpioSpiXfer (Cmd, NULL, sizeof (Cmd));
}

STATIC
EFI_STATUS
NvtReadMem (
  IN  UINT32  Address,
  OUT UINT8   *Buffer,
  IN  UINTN   Length
  )
{
  EFI_STATUS  Status;
  UINT8       Tx[128];
  UINT8       Rx[128];

  if ((Buffer == NULL) || (Length == 0) || (Length + 2 > sizeof (Tx))) {
    return EFI_INVALID_PARAMETER;
  }

  Status = NvtSetPage (Address);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (Tx, Length + 2);
  Tx[0] = (UINT8)(Address & 0x7FU);

  Status = GpioSpiXfer (Tx, Rx, Length + 2);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  CopyMem (Buffer, Rx + 2, Length);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
NvtWriteMem (
  IN UINT32       Address,
  IN CONST UINT8  *Data,
  IN UINTN        Length
  )
{
  EFI_STATUS  Status;
  UINT8       Tx[64];

  if ((Data == NULL) || (Length == 0) || (Length + 1 > sizeof (Tx))) {
    return EFI_INVALID_PARAMETER;
  }

  Status = NvtSetPage (Address);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Tx[0] = (UINT8)((Address & 0x7FU) | 0x80U);
  CopyMem (Tx + 1, Data, Length);
  return GpioSpiXfer (Tx, NULL, Length + 1);
}

STATIC
EFI_STATUS
NvtWriteByte (
  IN UINT32  Address,
  IN UINT8   Value
  )
{
  return NvtWriteMem (Address, &Value, 1);
}

STATIC
EFI_STATUS
NvtWriteLe3 (
  IN UINT32  Address,
  IN UINT32  Value
  )
{
  UINT8  Buf[3];

  Buf[0] = (UINT8)(Value & 0xFFU);
  Buf[1] = (UINT8)((Value >> 8) & 0xFFU);
  Buf[2] = (UINT8)((Value >> 16) & 0xFFU);
  return NvtWriteMem (Address, Buf, sizeof (Buf));
}

STATIC
EFI_STATUS
NvtWriteLe4 (
  IN UINT32  Address,
  IN UINT32  Value
  )
{
  UINT8  Buf[4];

  Buf[0] = (UINT8)(Value & 0xFFU);
  Buf[1] = (UINT8)((Value >> 8) & 0xFFU);
  Buf[2] = (UINT8)((Value >> 16) & 0xFFU);
  Buf[3] = (UINT8)((Value >> 24) & 0xFFU);
  return NvtWriteMem (Address, Buf, sizeof (Buf));
}

STATIC
EFI_STATUS
NvtWriteSramBulk (
  IN UINT32       SramAddr,
  IN CONST UINT8  *Data,
  IN UINTN        Len,
  IN UINT8        *Scratch
  )
{
  UINTN  Done;

  Done = 0;
  while (Done < Len) {
    UINTN       Chunk = Len - Done;
    EFI_STATUS  Status;

    if (Chunk > NVT_BULK_CHUNK) {
      Chunk = NVT_BULK_CHUNK;
    }

    Status = NvtSetPage (SramAddr + (UINT32)Done);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Scratch[0] = (UINT8)(((SramAddr + Done) & 0x7FU) | 0x80U);
    CopyMem (Scratch + 1, Data + Done, Chunk);
    Status = GpioSpiXfer (Scratch, NULL, Chunk + 1);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Done += Chunk;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
NvtEngineReset (
  VOID
  )
{
  EFI_STATUS  Status;

  Status = NvtWriteByte (NVT_ENG_RST_ADDR, 0x5AU);
  if (!EFI_ERROR (Status)) {
    MicroSecondDelay (11000);
  }
  return Status;
}

STATIC
EFI_STATUS
NvtBootloaderReset (
  VOID
  )
{
  EFI_STATUS  Status;

  Status = NvtWriteByte (NVT_SWRST_SIF_ADDR, 0x69U);
  if (!EFI_ERROR (Status)) {
    MicroSecondDelay (5000);
  }
  return Status;
}

STATIC
BOOLEAN
NvtIdValid (
  IN CONST UINT8  *Id
  )
{
  return (Id[3] == 0x32U) && (Id[4] == 0x65U) && (Id[5] == 0x03U);
}

STATIC
EFI_STATUS
NvtReadChipId (
  IN  BOOLEAN  BootloaderStyle,
  OUT UINT8    *Id
  )
{
  EFI_STATUS  Status;

  if (BootloaderStyle) {
    UINT8  Zeros[6];

    ZeroMem (Zeros, sizeof (Zeros));
    Status = NvtWriteMem (NVT_CHIP_VER_TRIM_ADDR, Zeros, sizeof (Zeros));
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  return NvtReadMem (NVT_CHIP_VER_TRIM_ADDR, Id, 6);
}

STATIC
BOOLEAN
NvtCheckFwInfo (
  IN  UINT32  EventBuf,
  OUT UINT8   *FwVer OPTIONAL
  )
{
  UINT8  Info[8];
  UINTN  Attempt;

  for (Attempt = 0; Attempt < 4; Attempt++) {
    ZeroMem (Info, sizeof (Info));
    if (EFI_ERROR (NvtReadMem (EventBuf + NVT_EVENT_FWINFO, Info, sizeof (Info)))) {
      return FALSE;
    }
    if (((UINT8)(Info[0] + Info[1]) == 0xFFU) && (Info[0] != 0x00U) && (Info[0] != 0xFFU)) {
      if (FwVer != NULL) {
        *FwVer = Info[0];
      }
      return TRUE;
    }
    MicroSecondDelay (5000);
  }

  return FALSE;
}

//
// ------------------------- 无 Flash 固件解析与下发 -------------------------
//
STATIC
UINT32
ReadLe32 (
  IN CONST UINT8  *Buf,
  IN UINTN        Off
  )
{
  return (UINT32)Buf[Off] |
         ((UINT32)Buf[Off + 1] << 8) |
         ((UINT32)Buf[Off + 2] << 16) |
         ((UINT32)Buf[Off + 3] << 24);
}

STATIC
UINT32
NvtCrc32Words (
  IN CONST UINT8  *Data,
  IN UINTN        Len,
  IN UINTN        Avail
  )
{
  UINT32  Checksum = 0xFFFFFFFFU;
  UINTN   Words    = (Len + 4U) / 4U;
  UINTN   Idx;
  UINTN   Bit;

  for (Idx = 0; Idx < Words; Idx++) {
    UINT32  Word = 0;
    for (Bit = 0; Bit < 4U; Bit++) {
      UINTN  At = Idx * 4U + Bit;
      if (At < Avail) {
        Word |= (UINT32)Data[At] << (8U * Bit);
      }
    }
    Checksum ^= Word;
    for (Bit = 0; Bit < 32U; Bit++) {
      Checksum = ((Checksum & 0x80000000U) != 0U)
                 ? ((Checksum << 1) ^ 0x04C11DB7U)
                 : (Checksum << 1);
    }
  }

  return Checksum;
}

STATIC
BOOLEAN
NvtParseDlPartitions (
  IN  CONST UINT8  *Data,
  IN  UINTN        Size,
  OUT NVT_DL_PART  *Parts,
  OUT UINTN        *OutCount,
  OUT BOOLEAN      *OutCasc2
  )
{
  UINT32   End;
  BOOLEAN  Casc2;
  UINTN    InfoNum;
  UINTN    OvlyInfo;
  UINTN    OvlyNum;
  UINTN    Count;
  UINTN    Idx;
  UINT32   Pos;
  BOOLEAN  FoundHdr;

  if ((Data == NULL) || (Size < 0x40U)) {
    return FALSE;
  }

  End = ReadLe32 (Data, 0);
  if ((End < 0x30U) || (End > Size)) {
    return FALSE;
  }

  Casc2   = ((Data[0x20] & 0x02U) != 0U);
  InfoNum = 0;
  Pos     = 0x30U;
  if (Casc2) {
    while (Pos < End / 2U) {
      InfoNum++;
      Pos += 0x10U;
    }
    InfoNum += 1U;
  } else {
    while (Pos < End) {
      InfoNum++;
      Pos += 0x10U;
    }
  }

  OvlyInfo = (Data[0x28] & 0x10U) >> 4;
  OvlyNum  = (OvlyInfo != 0) ? (Data[0x28] & 0x0FU) : 0U;
  Count    = 2U + OvlyNum + InfoNum;
  if (Count > NVT_MAX_PARTITIONS) {
    return FALSE;
  }

  FoundHdr = FALSE;
  for (Idx = 0; Idx < Count; Idx++) {
    NVT_DL_PART  *Part = &Parts[Idx];

    ZeroMem (Part, sizeof (*Part));
    if (Idx < 2U) {
      Part->BinAddr  = ReadLe32 (Data, Idx * 12U);
      Part->SramAddr = ReadLe32 (Data, Idx * 12U + 4U);
      Part->Size     = ReadLe32 (Data, Idx * 12U + 8U);
      if ((Part->Size == 0U) || ((UINT64)Part->BinAddr + Part->Size > Size)) {
        return FALSE;
      }
      Part->Crc = ReadLe32 (Data, 0x18U + Idx * 4U);
      if (Part->Crc == 0U) {
        Part->Crc = NvtCrc32Words (Data + Part->BinAddr, Part->Size, Size - Part->BinAddr);
      }
    } else if (Idx < 2U + InfoNum) {
      UINT32  Off;
      if (!FoundHdr) {
        Off = 0x30U + 0x10U * (UINT32)(Idx - 2U);
      } else if (Casc2) {
        Off = End - 0x10U;
      } else {
        Off = 0x30U + 0x10U * (UINT32)(Idx - 2U);
      }
      if ((UINT64)Off + 16U > Size) {
        return FALSE;
      }
      Part->SramAddr = ReadLe32 (Data, Off);
      Part->Size     = ReadLe32 (Data, Off + 4U);
      Part->BinAddr  = ReadLe32 (Data, Off + 8U);
      Part->Crc      = ReadLe32 (Data, Off + 12U);
      if ((Part->BinAddr < End) && (Part->Size != 0U)) {
        FoundHdr = TRUE;
      }
    } else {
      UINT32  Off = Parts[1].BinAddr + 0x10U * (UINT32)(Idx - 2U - InfoNum);
      if ((UINT64)Off + 16U > Size) {
        return FALSE;
      }
      Part->SramAddr = ReadLe32 (Data, Off);
      Part->Size     = ReadLe32 (Data, Off + 4U);
      Part->BinAddr  = ReadLe32 (Data, Off + 8U);
      Part->Crc      = ReadLe32 (Data, Off + 12U);
    }

    if ((Part->Size != 0U) && ((UINT64)Part->BinAddr + Part->Size > Size)) {
      return FALSE;
    }
  }

  *OutCount = Count;
  *OutCasc2 = Casc2;
  return TRUE;
}

STATIC
EFI_STATUS
LoadFirmwareFromVolumes (
  OUT UINT8  **OutBuf,
  OUT UINTN  *OutSize
  )
{
  STATIC CONST CHAR16  *Paths[] = {
    L"\\EFI\\UniXNU\\firmware\\Touch\\novatek_nt36532_fw.bin",
    L"\\EFI\\UniXNU\\novatek_nt36532_fw.bin",
  };
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       HandleCount;
  UINTN       HIdx;
  UINTN       PIdx;

  *OutBuf  = NULL;
  *OutSize = 0;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status) || (HandleCount == 0)) {
    return EFI_NOT_FOUND;
  }

  for (HIdx = 0; HIdx < HandleCount; HIdx++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
    EFI_FILE_PROTOCOL                *Root;

    Status = gBS->HandleProtocol (Handles[HIdx], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
    if (EFI_ERROR (Status) || (Fs == NULL)) {
      continue;
    }

    Status = Fs->OpenVolume (Fs, &Root);
    if (EFI_ERROR (Status) || (Root == NULL)) {
      continue;
    }

    for (PIdx = 0; PIdx < ARRAY_SIZE (Paths); PIdx++) {
      EFI_FILE_PROTOCOL  *File;
      UINT8              *Buf;
      UINTN              ReadSize;

      Status = Root->Open (Root, &File, (CHAR16 *)Paths[PIdx], EFI_FILE_MODE_READ, 0);
      if (EFI_ERROR (Status) || (File == NULL)) {
        continue;
      }

      Buf = AllocatePool (NVT_FW_MAX_BYTES);
      if (Buf == NULL) {
        File->Close (File);
        Root->Close (Root);
        FreePool (Handles);
        return EFI_OUT_OF_RESOURCES;
      }

      ReadSize = NVT_FW_MAX_BYTES;
      Status   = File->Read (File, &ReadSize, Buf);
      File->Close (File);

      if (!EFI_ERROR (Status) && (ReadSize >= NVT_FW_MIN_BYTES) && (ReadSize < NVT_FW_MAX_BYTES)) {
        Root->Close (Root);
        FreePool (Handles);
        *OutBuf  = Buf;
        *OutSize = ReadSize;
        return EFI_SUCCESS;
      }

      FreePool (Buf);
    }

    Root->Close (Root);
  }

  FreePool (Handles);
  return EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
LoadFirmwareFromFv (
  OUT UINT8  **OutBuf,
  OUT UINTN  *OutSize
  )
{
  EFI_STATUS                     Status;
  EFI_HANDLE                     *Handles;
  UINTN                          HandleCount;
  UINTN                          Idx;
  EFI_FIRMWARE_VOLUME2_PROTOCOL  *Fv;
  VOID                           *Buf;
  UINTN                          Size;
  UINT32                         AuthStatus;

  *OutBuf  = NULL;
  *OutSize = 0;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiFirmwareVolume2ProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status) || (HandleCount == 0)) {
    return EFI_NOT_FOUND;
  }

  for (Idx = 0; Idx < HandleCount; Idx++) {
    Status = gBS->HandleProtocol (Handles[Idx], &gEfiFirmwareVolume2ProtocolGuid, (VOID **)&Fv);
    if (EFI_ERROR (Status) || (Fv == NULL)) {
      continue;
    }

    Buf        = NULL;
    Size       = 0;
    AuthStatus = 0;
    Status     = Fv->ReadSection (
                       Fv,
                       &gTb710fuTouchFirmwareFileGuid,
                       EFI_SECTION_RAW,
                       0,
                       &Buf,
                       &Size,
                       &AuthStatus
                       );
    if (!EFI_ERROR (Status) && (Buf != NULL)) {
      if ((Size >= NVT_FW_MIN_BYTES) && (Size <= NVT_FW_MAX_BYTES)) {
        FreePool (Handles);
        *OutBuf  = (UINT8 *)Buf;
        *OutSize = Size;
        return EFI_SUCCESS;
      }
      FreePool (Buf);
    }
  }

  FreePool (Handles);
  return EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
NvtDownloadFirmware (
  IN  CONST UINT8  *Image,
  IN  UINTN        Bytes,
  OUT UINT32       *FailStage
  )
{
  NVT_DL_PART  Parts[NVT_MAX_PARTITIONS];
  UINTN        Count;
  BOOLEAN      Casc2;
  UINT8        *Scratch;
  UINTN        Attempt;
  UINT32       PrimaryBuf;
  UINT32       AltBuf;
  UINT8        Zeros[7];
  EFI_STATUS   Status;

  *FailStage = 0;
  if (!NvtParseDlPartitions (Image, Bytes, Parts, &Count, &Casc2)) {
    *FailStage = 9;
    return EFI_LOAD_ERROR;
  }

  Scratch = AllocatePool (NVT_BULK_CHUNK + 1);
  if (Scratch == NULL) {
    *FailStage = 10;
    return EFI_OUT_OF_RESOURCES;
  }

  PrimaryBuf = mEventBuf;
  AltBuf     = (PrimaryBuf == NVT_EVENT_BUF_CASCADE) ? NVT_EVENT_BUF_SINGLE : NVT_EVENT_BUF_CASCADE;
  ZeroMem (Zeros, sizeof (Zeros));

  for (Attempt = 0; Attempt < 3; Attempt++) {
    UINTN  Idx;

    // Stage 1: Bootloader reset
    *FailStage = 1;
    Status     = NvtBootloaderReset ();
    if (EFI_ERROR (Status)) {
      continue;
    }

    // Stage 2: 写入 ILM/DLM 硬件 CRC 校验寄存器
    *FailStage = 2;
    Status     = NvtWriteLe3 (NVT_ILM_DES, Parts[0].SramAddr);
    if (!EFI_ERROR (Status)) {
      Status = NvtWriteLe3 (NVT_ILM_LENGTH, Parts[0].Size);
    }
    if (!EFI_ERROR (Status)) {
      Status = NvtWriteLe4 (NVT_G_ILM_CHECKSUM, Parts[0].Crc);
    }
    if (!EFI_ERROR (Status)) {
      Status = NvtWriteLe3 (NVT_DLM_DES, Parts[1].SramAddr);
    }
    if (!EFI_ERROR (Status)) {
      Status = NvtWriteLe3 (NVT_DLM_LENGTH, Parts[1].Size);
    }
    if (!EFI_ERROR (Status)) {
      Status = NvtWriteLe4 (NVT_G_DLM_CHECKSUM, Parts[1].Crc);
    }
    if (EFI_ERROR (Status)) {
      continue;
    }

    // Stage 3: 级联双核自动拷贝使能
    if (Casc2) {
      *FailStage = 3;
      Status     = NvtWriteByte (NVT_TX_AUTO_COPY_EN, 0x56U);
      if (EFI_ERROR (Status)) {
        continue;
      }
    }

    // Stage 4: 按分区批量写入 SRAM（厂商协议要求写 size+1 字节）
    *FailStage = 4;
    for (Idx = 0; Idx < Count; Idx++) {
      UINTN  WriteLen;
      if (Parts[Idx].Size == 0U) {
        continue;
      }
      WriteLen = Parts[Idx].Size + 1U;
      if ((UINT64)Parts[Idx].BinAddr + WriteLen > Bytes) {
        WriteLen = Parts[Idx].Size;
      }
      Status = NvtWriteSramBulk (Parts[Idx].SramAddr, Image + Parts[Idx].BinAddr, WriteLen, Scratch);
      if (EFI_ERROR (Status)) {
        break;
      }
    }
    if (EFI_ERROR (Status)) {
      continue;
    }

    // Stage 5: 等待级联自动拷贝完成
    if (Casc2) {
      UINTN  Poll;
      *FailStage = 5;
      Status     = EFI_TIMEOUT;
      for (Poll = 0; Poll < 200; Poll++) {
        UINT8  Val = 0xFFU;
        if (EFI_ERROR (NvtReadMem (NVT_TX_AUTO_COPY_EN, &Val, 1))) {
          Status = EFI_DEVICE_ERROR;
          break;
        }
        if (Val == 0U) {
          Status = EFI_SUCCESS;
          break;
        }
        MicroSecondDelay (1000);
      }
      if (EFI_ERROR (Status)) {
        continue;
      }
    }

    // Stage 6: 在两个候选事件缓冲上打开固件 CRC 使能
    *FailStage = 6;
    Status     = NvtWriteMem (PrimaryBuf + NVT_EVENT_RESET_COMP, Zeros, sizeof (Zeros));
    if (!EFI_ERROR (Status)) {
      Status = NvtWriteByte (PrimaryBuf + NVT_EVENT_HOST_CMD, NVT_HOST_CMD_FW_CRC);
    }
    if (!EFI_ERROR (Status)) {
      Status = NvtWriteMem (AltBuf + NVT_EVENT_RESET_COMP, Zeros, sizeof (Zeros));
    }
    if (!EFI_ERROR (Status)) {
      Status = NvtWriteByte (AltBuf + NVT_EVENT_HOST_CMD, NVT_HOST_CMD_FW_CRC);
    }
    if (EFI_ERROR (Status)) {
      continue;
    }

    // Stage 7: 释放 MCU
    *FailStage = 7;
    Status     = NvtWriteByte (NVT_BOOT_RDY, 1U);
    if (EFI_ERROR (Status)) {
      continue;
    }
    MicroSecondDelay (5000);

    // Stage 8: 轮询复位完成状态（0xA0..0xAF）并锁定事件缓冲地址
    *FailStage = 8;
    Status     = EFI_TIMEOUT;
    for (Idx = 0; Idx < 40; Idx++) {
      UINT8  Buf1[5];
      UINT8  Buf2[5];

      ZeroMem (Buf1, sizeof (Buf1));
      if (!EFI_ERROR (NvtReadMem (PrimaryBuf + NVT_EVENT_RESET_COMP, Buf1, sizeof (Buf1))) &&
          (Buf1[0] >= NVT_RESET_STATE_INIT) && (Buf1[0] <= NVT_RESET_STATE_MAX))
      {
        mEventBuf = PrimaryBuf;
        Status    = EFI_SUCCESS;
        break;
      }

      ZeroMem (Buf2, sizeof (Buf2));
      if (!EFI_ERROR (NvtReadMem (AltBuf + NVT_EVENT_RESET_COMP, Buf2, sizeof (Buf2))) &&
          (Buf2[0] >= NVT_RESET_STATE_INIT) && (Buf2[0] <= NVT_RESET_STATE_MAX))
      {
        mEventBuf = AltBuf;
        Status    = EFI_SUCCESS;
        break;
      }

      MicroSecondDelay (10000);
    }

    if (!EFI_ERROR (Status)) {
      *FailStage = 0;
      FreePool (Scratch);
      return EFI_SUCCESS;
    }
  }

  FreePool (Scratch);
  return EFI_DEVICE_ERROR;
}

//
// ------------------------- 探测与轮询 -------------------------
//
STATIC
BOOLEAN
ProbeAndBringUp (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Id[6];
  UINT8       Casc;
  UINT8       FwVer;
  UINT32      AltBuf;
  BOOLEAN     FwOk;
  UINTN       Attempt;
  UINT8       *FwBuf;
  UINTN       FwSize;
  UINT32      FailStage;

  GpioSpiSetupPins ();

  // 1. 先做非破坏性探测：热重启时若固件已在 SRAM 运行，直接就绪
  ZeroMem (Id, sizeof (Id));
  Status = NvtReadChipId (FALSE, Id);
  if (!EFI_ERROR (Status) && NvtIdValid (Id)) {
    Casc = 1;
    (VOID)NvtReadMem (NVT_ENB_CASC_ADDR, &Casc, 1);
    mEventBuf = ((Id[0] == 0x0EU) && ((Casc & 0x01U) == 0U))
                ? NVT_EVENT_BUF_CASCADE : NVT_EVENT_BUF_SINGLE;
    AltBuf = (mEventBuf == NVT_EVENT_BUF_CASCADE) ? NVT_EVENT_BUF_SINGLE : NVT_EVENT_BUF_CASCADE;
    FwVer  = 0;
    FwOk   = NvtCheckFwInfo (mEventBuf, &FwVer);
    if (!FwOk && NvtCheckFwInfo (AltBuf, &FwVer)) {
      mEventBuf = AltBuf;
      FwOk      = TRUE;
    }
    if (FwOk) {
      UnicodeSPrint (mTouchStatus, sizeof (mTouchStatus), L"已就绪(0x%02x)", FwVer);
      return TRUE;
    }
  }

  // 2. 冷启动进入 bootloader 识别芯片（0x5A -> 0x7FFF80, 0x69 -> 0x1FB43E）
  (VOID)NvtEngineReset ();
  ZeroMem (Id, sizeof (Id));
  for (Attempt = 0; Attempt < 5; Attempt++) {
    (VOID)NvtBootloaderReset ();
    ZeroMem (Id, sizeof (Id));
    if (!EFI_ERROR (NvtReadChipId (TRUE, Id)) && NvtIdValid (Id)) {
      break;
    }
    MicroSecondDelay (10000);
  }

  if (!NvtIdValid (Id)) {
    UnicodeSPrint (mTouchStatus, sizeof (mTouchStatus), L"未接通(%02x%02x%02x)", Id[0], Id[1], Id[2]);
    DEBUG ((DEBUG_WARN, "Tb710fuTouch: NT36532 未接通 ID=%02x %02x %02x %02x %02x %02x\n",
            Id[0], Id[1], Id[2], Id[3], Id[4], Id[5]));
    return FALSE;
  }

  mEventBuf = (Id[0] == 0x0EU) ? NVT_EVENT_BUF_CASCADE : NVT_EVENT_BUF_SINGLE;

  // 3. 优先从 SimpleFileSystem 运行时加载，缺失时回退到 UEFI FV 内置固件
  Status = LoadFirmwareFromVolumes (&FwBuf, &FwSize);
  if (EFI_ERROR (Status)) {
    Status = LoadFirmwareFromFv (&FwBuf, &FwSize);
  }
  if (EFI_ERROR (Status)) {
    UnicodeSPrint (mTouchStatus, sizeof (mTouchStatus), L"未找到固件");
    DEBUG ((DEBUG_WARN, "Tb710fuTouch: 未找到 novatek_nt36532_fw.bin (%r)\n", Status));
    return FALSE;
  }

  FailStage = 0;
  Status    = NvtDownloadFirmware (FwBuf, FwSize, &FailStage);
  FreePool (FwBuf);
  if (EFI_ERROR (Status)) {
    UnicodeSPrint (mTouchStatus, sizeof (mTouchStatus), L"固件失败(%u)", FailStage);
    DEBUG ((DEBUG_WARN, "Tb710fuTouch: 固件下发失败 stage=%u (%r)\n", FailStage, Status));
    return FALSE;
  }

  FwVer = 0;
  if (!NvtCheckFwInfo (mEventBuf, &FwVer)) {
    UnicodeSPrint (mTouchStatus, sizeof (mTouchStatus), L"固件失败(11)");
    return FALSE;
  }

  UnicodeSPrint (mTouchStatus, sizeof (mTouchStatus), L"已就绪(0x%02x)", FwVer);
  DEBUG ((DEBUG_INFO, "Tb710fuTouch: NT36532 固件下发成功 buf=0x%x fw=0x%02x\n", mEventBuf, FwVer));
  return TRUE;
}

STATIC
EFI_STATUS
EFIAPI
Tb710fuTouchPoll (
  IN  TB710FU_TOUCH_PROTOCOL  *This,
  OUT TB710FU_TOUCH_STATE     *State
  )
{
  EFI_STATUS  Status;
  UINT8       Report[NVT_REPORT_BYTES];
  UINTN       Index;
  UINTN       Recovery;
  UINTN       Watchdog;
  UINT32      Seen;
  BOOLEAN     Found;
  UINT32      BestX;
  UINT32      BestY;
  UINT8       BestSlot;
  UINT8       Points;

  if (State == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (State, sizeof (*State));
  State->MaxX = mTouchProtocol.MaxX;
  State->MaxY = mTouchProtocol.MaxY;

  if (!mControllerReady) {
    if (mInitAttempts < 3U) {
      if (mInitCooldown > 0U) {
        mInitCooldown--;
        return EFI_NOT_READY;
      }
      mInitAttempts++;
      mControllerReady = ProbeAndBringUp ();
      if (!mControllerReady) {
        mInitCooldown = 50U;   // 约 500ms 后重试，最多 3 次
        return EFI_NOT_READY;
      }
    } else {
      return EFI_NOT_READY;
    }
  }

  Status = NvtReadMem (mEventBuf, Report, sizeof (Report));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Recovery = 0;
  Watchdog = 0;
  for (Index = 0; Index < NVT_RECORD_SIZE; Index++) {
    if (Report[Index] == 0x77U) {
      Recovery++;
    }
    if ((Report[Index] == 0xFDU) || (Report[Index] == 0xFEU)) {
      Watchdog++;
    }
  }
  if ((Recovery == NVT_RECORD_SIZE) || (Watchdog == NVT_RECORD_SIZE)) {
    return EFI_SUCCESS;
  }

  Seen     = 0;
  Found    = FALSE;
  Points   = 0;
  BestSlot = 0;
  BestX    = 0;
  BestY    = 0;

  for (Index = 0; Index < NVT_MAX_POINTS; Index++) {
    CONST UINT8  *Slot = Report + Index * NVT_RECORD_SIZE;
    UINT8        Id    = (UINT8)(Slot[0] >> 3);
    UINT8        Type  = (UINT8)(Slot[0] & 0x07U);
    UINT32       X;
    UINT32       Y;

    if ((Id == 0) || (Id > NVT_MAX_POINTS) || ((Type != 1U) && (Type != 2U))) {
      continue;
    }
    if ((Seen & (1U << Id)) != 0) {
      continue;
    }

    X = (((UINT32)Slot[1] << 8) | Slot[2]) / 10U;
    Y = (((UINT32)Slot[3] << 8) | Slot[4]) / 10U;
    if ((X >= State->MaxX) || (Y >= State->MaxY)) {
      continue;
    }

    Seen |= (1U << Id);
    Points++;
    if (!Found || (Id < BestSlot)) {
      Found    = TRUE;
      BestSlot = Id;
      BestX    = X;
      BestY    = Y;
    }
  }

  if (Found) {
    State->Down   = TRUE;
    State->Points = Points;
    State->X      = BestX;
    State->Y      = BestY;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
InitializeTb710fuTouch (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  mTlmmBase        = (UINTN)PcdGet32 (PcdTlmmBase);
  mControllerReady = FALSE;
  mInitAttempts    = 0;
  mInitCooldown    = 0;

  mTouchProtocol.Poll           = Tb710fuTouchPoll;
  mTouchProtocol.MaxX           = PcdGet32 (PcdTouchMaxX);
  mTouchProtocol.MaxY           = PcdGet32 (PcdTouchMaxY);
  mTouchProtocol.ControllerName = L"Novatek NT36532";
  mTouchProtocol.FirmwareName   = mTouchStatus;

  Status = gBS->InstallProtocolInterface (
                  &ImageHandle,
                  &gTb710fuTouchProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mTouchProtocol
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuTouch: 安装协议失败 (%r)\n", Status));
    return Status;
  }

  return EFI_SUCCESS;
}
