/** @file
  TB710FU A/B 槽位读写实现（GPT 属性 + CRC 重算）。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DiskIo.h>
#include <Uefi/UefiGpt.h>

#include "Library/Tb710fuBootSlotLib.h"
#include "Tb710fuBoard.h"

//
// 上限保护：真实 GPT 一般 128 项 x 128 字节，这里给足余量但不无限读。
//
#define MAX_GPT_ENTRIES        1024U
#define MAX_GPT_ENTRY_SIZE     512U

STATIC CONST CHAR8 *mAbPrefixes[] = {
  TB710FU_AB_PREFIX_BOOT,
  TB710FU_AB_PREFIX_INIT_BOOT,
  TB710FU_AB_PREFIX_VENDOR_BOOT,
  TB710FU_AB_PREFIX_RECOVERY,
  TB710FU_AB_PREFIX_DTBO,
  TB710FU_AB_PREFIX_VBMETA,
  TB710FU_AB_PREFIX_VBMETA_SYSTEM,
  TB710FU_AB_PREFIX_VBMETA_VENDOR,
  TB710FU_AB_PREFIX_UEFI,
  TB710FU_AB_PREFIX_SYSTEM,
  TB710FU_AB_PREFIX_VENDOR,
  TB710FU_AB_PREFIX_PRODUCT,
  TB710FU_AB_PREFIX_ODM,
  NULL
};

CONST CHAR16 *
EFIAPI
Tb710fuSlotName (
  IN UINT8 Slot
  )
{
  switch (Slot) {
    case TB710FU_SLOT_A:
      return L"A";
    case TB710FU_SLOT_B:
      return L"B";
    default:
      return L"未知";
  }
}

/**
  把分区名（UTF-16，内容为 ASCII）复制成 ASCII 字符串。
**/
STATIC
UINTN
PartitionNameToAscii (
  IN  CONST CHAR16 *Name,
  OUT CHAR8        *Buffer,
  IN  UINTN        BufferSize
  )
{
  UINTN Index;

  for (Index = 0; (Index + 1 < BufferSize) && (Name[Index] != 0); Index++) {
    Buffer[Index] = (CHAR8)Name[Index];
  }
  Buffer[Index] = '\0';
  return Index;
}

/**
  判断分区名是否属于需要一起切换的 A/B 分区。
**/
STATIC
BOOLEAN
IsAbPartition (
  IN CONST CHAR16 *Name,
  OUT UINT8       *Slot
  )
{
  CHAR8  Ascii[40];
  UINTN  Len;
  UINTN  Index;

  if (Name == NULL) {
    return FALSE;
  }

  Len = PartitionNameToAscii (Name, Ascii, sizeof (Ascii));
  if (Len < 3) {
    return FALSE;
  }

  if ((Ascii[Len - 2] != '_') || ((Ascii[Len - 1] != 'a') && (Ascii[Len - 1] != 'b'))) {
    return FALSE;
  }

  *Slot = (Ascii[Len - 1] == 'a') ? TB710FU_SLOT_A : TB710FU_SLOT_B;

  for (Index = 0; mAbPrefixes[Index] != NULL; Index++) {
    UINTN PrefixLen = AsciiStrLen (mAbPrefixes[Index]);
    if ((Len > PrefixLen) &&
        (AsciiStrnCmp (Ascii, mAbPrefixes[Index], PrefixLen) == 0) &&
        (Ascii[PrefixLen] == '_'))
    {
      return TRUE;
    }
  }

  return FALSE;
}

#define GPT_LBA_BYTES  512ULL

/**
  以 GPT 的 512 字节 LBA 单位读取任意字节区间。
  当 BlockIo 的逻辑块大于 512 字节（如 4K UFS）时，按整块读取后切片。
**/
STATIC
EFI_STATUS
GptReadBytes (
  IN  EFI_DISK_IO_PROTOCOL   *DiskIo,
  IN  EFI_BLOCK_IO_PROTOCOL  *BlockIo,
  IN  UINT64                 Offset,
  IN  UINTN                  Size,
  OUT VOID                   *Buffer
  )
{
  UINT32      BlockSize;
  EFI_STATUS  Status;
  UINT64      Start;
  UINT64      End;
  UINT8       *Tmp;

  BlockSize = BlockIo->Media->BlockSize;
  if (BlockSize <= GPT_LBA_BYTES) {
    return DiskIo->ReadDisk (DiskIo, BlockIo->Media->MediaId, Offset, Size, Buffer);
  }

  Start = Offset & ~((UINT64)BlockSize - 1);
  End   = (Offset + Size + BlockSize - 1) & ~((UINT64)BlockSize - 1);
  Tmp   = AllocatePool ((UINTN)(End - Start));
  if (Tmp == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = DiskIo->ReadDisk (DiskIo, BlockIo->Media->MediaId, Start, (UINTN)(End - Start), Tmp);
  if (!EFI_ERROR (Status)) {
    CopyMem (Buffer, Tmp + (UINTN)(Offset - Start), Size);
  }
  FreePool (Tmp);
  return Status;
}

/**
  以 GPT 的 512 字节 LBA 单位写入任意字节区间（整块读-改-写）。
**/
STATIC
EFI_STATUS
GptWriteBytes (
  IN EFI_DISK_IO_PROTOCOL   *DiskIo,
  IN EFI_BLOCK_IO_PROTOCOL  *BlockIo,
  IN UINT64                 Offset,
  IN UINTN                  Size,
  IN CONST VOID             *Buffer
  )
{
  UINT32      BlockSize;
  EFI_STATUS  Status;
  UINT64      Start;
  UINT64      End;
  UINT8       *Tmp;

  BlockSize = BlockIo->Media->BlockSize;
  if (BlockSize <= GPT_LBA_BYTES) {
    return DiskIo->WriteDisk (DiskIo, BlockIo->Media->MediaId, Offset, Size, (VOID *)Buffer);
  }

  Start = Offset & ~((UINT64)BlockSize - 1);
  End   = (Offset + Size + BlockSize - 1) & ~((UINT64)BlockSize - 1);
  Tmp   = AllocatePool ((UINTN)(End - Start));
  if (Tmp == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = DiskIo->ReadDisk (DiskIo, BlockIo->Media->MediaId, Start, (UINTN)(End - Start), Tmp);
  if (!EFI_ERROR (Status)) {
    CopyMem (Tmp + (UINTN)(Offset - Start), Buffer, Size);
    Status = DiskIo->WriteDisk (DiskIo, BlockIo->Media->MediaId, Start, (UINTN)(End - Start), Tmp);
  }
  FreePool (Tmp);
  return Status;
}

/**
  从指定 LBA 读 GPT 头并做基本校验。
**/
STATIC
EFI_STATUS
ReadGptHeader (
  IN  EFI_DISK_IO_PROTOCOL           *DiskIo,
  IN  EFI_BLOCK_IO_PROTOCOL          *BlockIo,
  IN  EFI_LBA                        Lba,
  OUT EFI_PARTITION_TABLE_HEADER     *Header
  )
{
  EFI_STATUS  Status;

  Status = GptReadBytes (
                     DiskIo,
                     BlockIo,
                     MultU64x32 (Lba, GPT_LBA_BYTES),
                     sizeof (EFI_PARTITION_TABLE_HEADER),
                     Header
                     );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (ReadUnaligned64 ((CONST UINT64 *)&Header->Header.Signature) !=
      SIGNATURE_64 ('E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'))
  {
    return EFI_NOT_FOUND;
  }

  if ((Header->Header.HeaderSize < 92) || (Header->Header.HeaderSize > sizeof (EFI_PARTITION_TABLE_HEADER))) {
    return EFI_VOLUME_CORRUPTED;
  }

  if ((Header->SizeOfPartitionEntry < sizeof (EFI_PARTITION_ENTRY)) ||
      (Header->SizeOfPartitionEntry > MAX_GPT_ENTRY_SIZE) ||
      (Header->NumberOfPartitionEntries == 0) ||
      (Header->NumberOfPartitionEntries > MAX_GPT_ENTRIES))
  {
    return EFI_VOLUME_CORRUPTED;
  }

  return EFI_SUCCESS;
}

/**
  校验 GPT 头自身的 CRC32。
**/
STATIC
BOOLEAN
IsGptHeaderCrcValid (
  IN EFI_PARTITION_TABLE_HEADER *Header
  )
{
  UINT32  Crc;
  UINT32  Saved;

  Saved = Header->Header.CRC32;
  Header->Header.CRC32 = 0;
  Crc = CalculateCrc32 (Header, Header->Header.HeaderSize);
  Header->Header.CRC32 = Saved;

  return (Crc == Saved);
}

/**
  读分区项数组。
**/
STATIC
EFI_STATUS
ReadEntries (
  IN  EFI_DISK_IO_PROTOCOL       *DiskIo,
  IN  EFI_BLOCK_IO_PROTOCOL      *BlockIo,
  IN  EFI_PARTITION_TABLE_HEADER *Header,
  OUT EFI_PARTITION_ENTRY        **Entries,
  OUT UINTN                      *EntriesSize
  )
{
  EFI_STATUS  Status;
  UINTN       Size;

  Size = (UINTN)Header->NumberOfPartitionEntries * Header->SizeOfPartitionEntry;
  *Entries = AllocateZeroPool (Size);
  if (*Entries == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = GptReadBytes (
                     DiskIo,
                     BlockIo,
                     MultU64x32 (Header->PartitionEntryLBA, GPT_LBA_BYTES),
                     Size,
                     *Entries
                     );
  if (EFI_ERROR (Status)) {
    FreePool (*Entries);
    *Entries = NULL;
    return Status;
  }

  *EntriesSize = Size;
  return EFI_SUCCESS;
}

/**
  校验分区项数组 CRC32。
**/
STATIC
BOOLEAN
IsEntriesCrcValid (
  IN EFI_PARTITION_TABLE_HEADER *Header,
  IN EFI_PARTITION_ENTRY        *Entries,
  IN UINTN                      EntriesSize
  )
{
  return (CalculateCrc32 (Entries, EntriesSize) == Header->PartitionEntryArrayCRC32);
}

/**
  判断一块磁盘是否适合承载系统槽位。

  只接受内置、已就绪的整盘：U 盘上的同名 A/B 分区或 misc 不能接管
  GPT 切换与 BCB 写入。
**/
STATIC
BOOLEAN
IsUsableDisk (
  IN EFI_BLOCK_IO_PROTOCOL  *BlockIo
  )
{
  if ((BlockIo->Media == NULL) || BlockIo->Media->LogicalPartition) {
    return FALSE;
  }
  if (BlockIo->Media->RemovableMedia || !BlockIo->Media->MediaPresent) {
    return FALSE;
  }
  return TRUE;
}

/**
  在给定磁盘上统计 A/B 分区并判断活动槽。
**/
STATIC
EFI_STATUS
InspectDisk (
  IN  EFI_DISK_IO_PROTOCOL       *DiskIo,
  IN  EFI_BLOCK_IO_PROTOCOL      *BlockIo,
  OUT TB710FU_SLOT_INFO          *Info
  )
{
  EFI_STATUS                  Status;
  EFI_PARTITION_TABLE_HEADER  Header;
  EFI_PARTITION_ENTRY         *Entries;
  UINTN                       EntriesSize;
  UINTN                       Index;
  UINT8                       Slot;
  UINTN                       CountA;
  UINTN                       CountB;
  UINTN                       ActiveA;
  UINTN                       ActiveB;

  if (!IsUsableDisk (BlockIo)) {
    return EFI_NOT_FOUND;
  }

  Status = ReadGptHeader (DiskIo, BlockIo, 1, &Header);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (!IsGptHeaderCrcValid (&Header)) {
    DEBUG ((DEBUG_WARN, "Tb710fuSlot: 主 GPT 头 CRC 无效\n"));
    return EFI_VOLUME_CORRUPTED;
  }

  Status = ReadEntries (DiskIo, BlockIo, &Header, &Entries, &EntriesSize);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (!IsEntriesCrcValid (&Header, Entries, EntriesSize)) {
    DEBUG ((DEBUG_WARN, "Tb710fuSlot: 分区项 CRC 无效\n"));
    FreePool (Entries);
    return EFI_VOLUME_CORRUPTED;
  }

  CountA  = 0;
  CountB  = 0;
  ActiveA = 0;
  ActiveB = 0;

  for (Index = 0; Index < Header.NumberOfPartitionEntries; Index++) {
    if (IsZeroGuid (&Entries[Index].PartitionTypeGUID)) {
      continue;
    }
    if (!IsAbPartition (Entries[Index].PartitionName, &Slot)) {
      continue;
    }
    if (Slot == TB710FU_SLOT_A) {
      CountA++;
      if ((Entries[Index].Attributes & TB710FU_AB_ATTR_SLOT_ACTIVE) != 0) {
        ActiveA++;
      }
    } else {
      CountB++;
      if ((Entries[Index].Attributes & TB710FU_AB_ATTR_SLOT_ACTIVE) != 0) {
        ActiveB++;
      }
    }
  }

  FreePool (Entries);

  if ((CountA == 0) && (CountB == 0)) {
    return EFI_NOT_FOUND;
  }

  Info->HasGpt            = TRUE;
  Info->SlotCount         = (UINT8)((CountA > 0) && (CountB > 0) ? 2 : 1);
  Info->AbPartitionCount  = CountA + CountB;
  if (ActiveB > ActiveA) {
    Info->ActiveSlot = TB710FU_SLOT_B;
  } else if (ActiveA > ActiveB) {
    Info->ActiveSlot = TB710FU_SLOT_A;
  } else {
    Info->ActiveSlot = (CountA == 0) ? TB710FU_SLOT_B : TB710FU_SLOT_UNKNOWN;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
Tb710fuSlotDetectUefiSlot (
  OUT UINT8  *UefiSlot
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 *Handles;
  UINTN                      HandleCount;
  UINTN                      Index;
  EFI_BLOCK_IO_PROTOCOL      *BlockIo;
  EFI_DISK_IO_PROTOCOL       *DiskIo;
  EFI_PARTITION_TABLE_HEADER Header;
  EFI_PARTITION_ENTRY        *Entries;
  UINTN                      EntriesSize;
  UINTN                      EntryIndex;
  UINT8                      Slot;
  UINT8                      Found;
  UINT8                      Buffer[4096];
  CHAR8                      NameAscii[36];

  if (UefiSlot == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *UefiSlot = TB710FU_SLOT_UNKNOWN;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &HandleCount, &Handles);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Found = 0;
  for (Index = 0; Index < HandleCount; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo))) {
      continue;
    }
    if (!IsUsableDisk (BlockIo)) {
      continue;
    }
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiDiskIoProtocolGuid, (VOID **)&DiskIo))) {
      continue;
    }
    if (EFI_ERROR (ReadGptHeader (DiskIo, BlockIo, 1, &Header))) {
      continue;
    }
    if (!IsGptHeaderCrcValid (&Header)) {
      continue;
    }
    if (EFI_ERROR (ReadEntries (DiskIo, BlockIo, &Header, &Entries, &EntriesSize))) {
      continue;
    }
    if (!IsEntriesCrcValid (&Header, Entries, EntriesSize)) {
      FreePool (Entries);
      continue;
    }

    for (EntryIndex = 0; EntryIndex < Header.NumberOfPartitionEntries; EntryIndex++) {
      if (!IsAbPartition (Entries[EntryIndex].PartitionName, &Slot)) {
        continue;
      }
      PartitionNameToAscii (Entries[EntryIndex].PartitionName, NameAscii, sizeof (NameAscii));
      if (AsciiStrCmp (NameAscii, (Slot == TB710FU_SLOT_A) ? "boot_a" : "boot_b") != 0) {
        continue;
      }
      if (EFI_ERROR (GptReadBytes (DiskIo, BlockIo, MultU64x32 (Entries[EntryIndex].StartingLBA, 512),
                                   sizeof (Buffer), Buffer))) {
        continue;
      }
      //
      // 只认 FV 头里的 _FVH（FV 基址偏移 0x28）。
      // 不能只看 MZ：Android 内核的 EFI stub 也是 PE，两个槽都会被误判成 UEFI。
      //
      if (CompareMem (Buffer + 40, "_FVH", 4) == 0) {
        Found |= (Slot == TB710FU_SLOT_A) ? 0x1 : 0x2;
      }
    }
    FreePool (Entries);
  }
  FreePool (Handles);

  if (Found == 0x1) {
    *UefiSlot = TB710FU_SLOT_A;
    return EFI_SUCCESS;
  }
  if (Found == 0x2) {
    *UefiSlot = TB710FU_SLOT_B;
    return EFI_SUCCESS;
  }
  return EFI_NOT_FOUND;
}


/**
  写 Android bootloader_message（BCB）到 misc 分区。
  保留结构体其余字节，只清 command/status 并按参数填写。
**/
EFI_STATUS
EFIAPI
Tb710fuBootSlotWriteBcb (
  IN CONST CHAR8  *Command,
  IN CONST CHAR8  *RecoveryArgs OPTIONAL
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 *Handles;
  UINTN                      HandleCount;
  UINTN                      Index;
  EFI_BLOCK_IO_PROTOCOL      *BlockIo;
  EFI_DISK_IO_PROTOCOL       *DiskIo;
  EFI_PARTITION_TABLE_HEADER Header;
  EFI_PARTITION_ENTRY        *Entries;
  UINTN                      EntriesSize;
  UINTN                      EntryIndex;
  UINT64                     StartLba;
  UINT8                      *Buffer;
  CHAR8                      NameAscii[36];
  BOOLEAN                    Found;

  if (Command == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &HandleCount, &Handles);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Found  = FALSE;
  StartLba = 0;
  for (Index = 0; Index < HandleCount && !Found; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo))) {
      continue;
    }
    if (!IsUsableDisk (BlockIo)) {
      continue;
    }
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiDiskIoProtocolGuid, (VOID **)&DiskIo))) {
      continue;
    }
    if (EFI_ERROR (ReadGptHeader (DiskIo, BlockIo, 1, &Header)) ||
        EFI_ERROR (ReadEntries (DiskIo, BlockIo, &Header, &Entries, &EntriesSize))) {
      continue;
    }
    if (!IsGptHeaderCrcValid (&Header) ||
        !IsEntriesCrcValid (&Header, Entries, EntriesSize)) {
      FreePool (Entries);
      continue;
    }
    for (EntryIndex = 0; EntryIndex < Header.NumberOfPartitionEntries; EntryIndex++) {
      if (IsZeroGuid (&Entries[EntryIndex].PartitionTypeGUID)) {
        continue;
      }
      PartitionNameToAscii (Entries[EntryIndex].PartitionName, NameAscii, sizeof (NameAscii));
      if (AsciiStrCmp (NameAscii, "misc") == 0) {
        if ((Entries[EntryIndex].EndingLBA < Entries[EntryIndex].StartingLBA) ||
            ((Entries[EntryIndex].EndingLBA - Entries[EntryIndex].StartingLBA + 1) < 8))
        {
          // BCB 需要 4096 字节，即 8 个 512 字节 LBA。
          continue;
        }
        StartLba = Entries[EntryIndex].StartingLBA;
        Found    = TRUE;
        break;
      }
    }
    FreePool (Entries);
    if (!Found) {
      continue;
    }

    Buffer = AllocateZeroPool (4096);
    if (Buffer == NULL) {
      FreePool (Handles);
      return EFI_OUT_OF_RESOURCES;
    }

    Status = GptReadBytes (DiskIo, BlockIo, MultU64x32 (StartLba, GPT_LBA_BYTES), 4096, Buffer);
    if (!EFI_ERROR (Status)) {
      // command[32] @0, status[32] @32, recovery[768] @64
      ZeroMem (Buffer, 64 + 768);
      AsciiStrnCpyS ((CHAR8 *)Buffer, 32, Command, 31);
      if (RecoveryArgs != NULL) {
        AsciiStrnCpyS ((CHAR8 *)Buffer + 64, 768, RecoveryArgs, 767);
      }
      Status = GptWriteBytes (DiskIo, BlockIo, MultU64x32 (StartLba, GPT_LBA_BYTES), 4096, Buffer);
      if (!EFI_ERROR (Status) && (BlockIo->FlushBlocks != NULL)) {
        Status = BlockIo->FlushBlocks (BlockIo);
      }
    }
    FreePool (Buffer);
  }
  FreePool (Handles);

  if (!Found) {
    return EFI_NOT_FOUND;
  }
  return Status;
}

EFI_STATUS
EFIAPI
Tb710fuSlotQuery (
  OUT TB710FU_SLOT_INFO        *Info,
  OUT EFI_HANDLE               *DiskHandle OPTIONAL,
  OUT EFI_BLOCK_IO_PROTOCOL    **BlockIoOut OPTIONAL,
  OUT EFI_DISK_IO_PROTOCOL     **DiskIoOut OPTIONAL
  )
{
  EFI_STATUS              Status;
  EFI_HANDLE              *Handles;
  UINTN                   HandleCount;
  UINTN                   Index;
  EFI_BLOCK_IO_PROTOCOL   *BlockIo;
  EFI_DISK_IO_PROTOCOL    *DiskIo;
  TB710FU_SLOT_INFO       Local;

  if (Info == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (Info, sizeof (*Info));
  Info->ActiveSlot = TB710FU_SLOT_UNKNOWN;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiBlockIoProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    return EFI_NOT_FOUND;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
    if (EFI_ERROR (Status)) {
      continue;
    }

    if (!IsUsableDisk (BlockIo)) {
      continue;
    }

    Status = gBS->HandleProtocol (Handles[Index], &gEfiDiskIoProtocolGuid, (VOID **)&DiskIo);
    if (EFI_ERROR (Status)) {
      continue;
    }

    Status = InspectDisk (DiskIo, BlockIo, &Local);
    if (EFI_ERROR (Status) || !Local.HasGpt) {
      continue;
    }

    CopyMem (Info, &Local, sizeof (*Info));
    if (DiskHandle != NULL) {
      *DiskHandle = Handles[Index];
    }
    if (BlockIoOut != NULL) {
      *BlockIoOut = BlockIo;
    }
    if (DiskIoOut != NULL) {
      *DiskIoOut = DiskIo;
    }
    FreePool (Handles);
    return EFI_SUCCESS;
  }

  FreePool (Handles);
  return EFI_NOT_FOUND;
}

/**
  回读并校验刚写入的 GPT 头，确认 CRC 与分区项 CRC 一致。
**/
STATIC
EFI_STATUS
VerifyGptCopy (
  IN EFI_DISK_IO_PROTOCOL       *DiskIo,
  IN EFI_BLOCK_IO_PROTOCOL      *BlockIo,
  IN EFI_PARTITION_TABLE_HEADER *Expected
  )
{
  EFI_STATUS              Status;
  EFI_PARTITION_TABLE_HEADER  Header;
  EFI_PARTITION_ENTRY     *Entries;
  UINTN                   EntriesSize;

  if (EFI_ERROR (ReadGptHeader (DiskIo, BlockIo, Expected->MyLBA, &Header))) {
    return EFI_DEVICE_ERROR;
  }
  if (!IsGptHeaderCrcValid (&Header)) {
    return EFI_DEVICE_ERROR;
  }
  if ((Header.MyLBA != Expected->MyLBA) ||
      (Header.PartitionEntryLBA != Expected->PartitionEntryLBA) ||
      (Header.PartitionEntryArrayCRC32 != Expected->PartitionEntryArrayCRC32))
  {
    return EFI_DEVICE_ERROR;
  }

  // 头 CRC 正确不代表分区项写成功：再回读分区项并校验数组 CRC。
  Status = ReadEntries (DiskIo, BlockIo, &Header, &Entries, &EntriesSize);
  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }
  if (!IsEntriesCrcValid (&Header, Entries, EntriesSize)) {
    FreePool (Entries);
    return EFI_DEVICE_ERROR;
  }
  FreePool (Entries);

  return EFI_SUCCESS;
}

/**
  写回一份 GPT：分区项 + 头（主/备各一次）。

  先写备份副本，再写主副本：任一步掉电时，至少保留一份完整 GPT。
**/
STATIC
EFI_STATUS
CommitGpt (
  IN EFI_DISK_IO_PROTOCOL       *DiskIo,
  IN EFI_BLOCK_IO_PROTOCOL      *BlockIo,
  IN EFI_PARTITION_TABLE_HEADER *Primary,
  IN EFI_PARTITION_TABLE_HEADER *Backup,
  IN EFI_PARTITION_ENTRY        *Entries,
  IN UINTN                      EntriesSize
  )
{
  EFI_STATUS  Status;
  UINT32      EntriesCrc;

  EntriesCrc = CalculateCrc32 (Entries, EntriesSize);

  Backup->PartitionEntryArrayCRC32  = EntriesCrc;
  Backup->Header.CRC32              = 0;
  Backup->Header.CRC32              = CalculateCrc32 (Backup, Backup->Header.HeaderSize);
  Primary->PartitionEntryArrayCRC32 = EntriesCrc;
  Primary->Header.CRC32             = 0;
  Primary->Header.CRC32             = CalculateCrc32 (Primary, Primary->Header.HeaderSize);

  // 1. 备份分区项
  Status = GptWriteBytes (
                     DiskIo,
                     BlockIo,
                     MultU64x32 (Backup->PartitionEntryLBA, GPT_LBA_BYTES),
                     EntriesSize,
                     Entries
                     );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // 2. 备份头
  Status = GptWriteBytes (
                     DiskIo,
                     BlockIo,
                     MultU64x32 (Backup->MyLBA, GPT_LBA_BYTES),
                     Backup->Header.HeaderSize,
                     Backup
                     );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // 3. 主分区项
  Status = GptWriteBytes (
                     DiskIo,
                     BlockIo,
                     MultU64x32 (Primary->PartitionEntryLBA, GPT_LBA_BYTES),
                     EntriesSize,
                     Entries
                     );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // 4. 主头
  Status = GptWriteBytes (
                     DiskIo,
                     BlockIo,
                     MultU64x32 (Primary->MyLBA, GPT_LBA_BYTES),
                     Primary->Header.HeaderSize,
                     Primary
                     );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((BlockIo->FlushBlocks != NULL) && EFI_ERROR (BlockIo->FlushBlocks (BlockIo))) {
    return EFI_DEVICE_ERROR;
  }

  if (EFI_ERROR (VerifyGptCopy (DiskIo, BlockIo, Primary)) ||
      EFI_ERROR (VerifyGptCopy (DiskIo, BlockIo, Backup)))
  {
    DEBUG ((DEBUG_ERROR, "Tb710fuBootSlot: GPT 写后回读校验失败\n"));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
Tb710fuSlotSetActive (
  IN  UINT8                      TargetSlot,
  IN  BOOLEAN                    DryRun,
  OUT TB710FU_SLOT_APPLY_RESULT  *Result OPTIONAL
  )
{
  EFI_STATUS                  Status;
  EFI_HANDLE                  DiskHandle;
  EFI_BLOCK_IO_PROTOCOL       *BlockIo;
  EFI_DISK_IO_PROTOCOL        *DiskIo;
  EFI_PARTITION_TABLE_HEADER  Primary;
  EFI_PARTITION_TABLE_HEADER  Backup;
  EFI_PARTITION_ENTRY         *Entries;
  UINTN                       EntriesSize;
  UINTN                       Index;
  UINT8                       Slot;
  UINTN                       Changed;
  TB710FU_SLOT_INFO           Info;
  UINT8                       WantSuffix;

  if ((TargetSlot != TB710FU_SLOT_A) && (TargetSlot != TB710FU_SLOT_B)) {
    return EFI_INVALID_PARAMETER;
  }

  if (Result != NULL) {
    ZeroMem (Result, sizeof (*Result));
  }

  Status = Tb710fuSlotQuery (&Info, &DiskHandle, &BlockIo, &DiskIo);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuSlot: 找不到带 A/B 分区的 GPT 磁盘 (%r)\n", Status));
    return Status;
  }

  if (BlockIo->Media->ReadOnly) {
    return EFI_WRITE_PROTECTED;
  }

  Status = ReadGptHeader (DiskIo, BlockIo, 1, &Primary);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (!IsGptHeaderCrcValid (&Primary)) {
    return EFI_ABORTED;
  }

  Status = ReadGptHeader (DiskIo, BlockIo, Primary.AlternateLBA, &Backup);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuSlot: 备份 GPT 头不可读，中止写入\n"));
    return EFI_ABORTED;
  }

  if (!IsGptHeaderCrcValid (&Backup)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuSlot: 备份 GPT 头 CRC 无效，中止写入\n"));
    return EFI_ABORTED;
  }

  Status = ReadEntries (DiskIo, BlockIo, &Primary, &Entries, &EntriesSize);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (!IsEntriesCrcValid (&Primary, Entries, EntriesSize)) {
    FreePool (Entries);
    return EFI_ABORTED;
  }

  WantSuffix = TargetSlot;
  Changed    = 0;

  for (Index = 0; Index < Primary.NumberOfPartitionEntries; Index++) {
    if (IsZeroGuid (&Entries[Index].PartitionTypeGUID)) {
      continue;
    }
    if (!IsAbPartition (Entries[Index].PartitionName, &Slot)) {
      continue;
    }

    if (Slot == WantSuffix) {
      if ((Entries[Index].Attributes & TB710FU_AB_ATTR_SLOT_ACTIVE) == 0) {
        Entries[Index].Attributes |= TB710FU_AB_ATTR_SLOT_ACTIVE;
        Changed++;
      }
    } else {
      if ((Entries[Index].Attributes & TB710FU_AB_ATTR_SLOT_ACTIVE) != 0) {
        Entries[Index].Attributes &= ~TB710FU_AB_ATTR_SLOT_ACTIVE;
        Changed++;
      }
    }
  }

  if (Changed == 0) {
    DEBUG ((DEBUG_INFO, "Tb710fuSlot: 槽 %s 已是活动槽，无需写入\n", Tb710fuSlotName (TargetSlot)));
    if (Result != NULL) {
      Result->Changed        = FALSE;
      Result->PartitionCount = Info.AbPartitionCount;
    }
    FreePool (Entries);
    return EFI_SUCCESS;
  }

  if (DryRun) {
    DEBUG ((DEBUG_INFO, "Tb710fuSlot: [演练] 将改动 %u 项，目标槽 %s\n", Changed, Tb710fuSlotName (TargetSlot)));
    if (Result != NULL) {
      Result->Changed        = TRUE;
      Result->PartitionCount = Info.AbPartitionCount;
    }
    FreePool (Entries);
    return EFI_SUCCESS;
  }

  Status = CommitGpt (DiskIo, BlockIo, &Primary, &Backup, Entries, EntriesSize);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuSlot: 写 GPT 失败 (%r)\n", Status));
  } else {
    DEBUG ((DEBUG_INFO, "Tb710fuSlot: 已切换 %u 项到槽 %s\n", Changed, Tb710fuSlotName (TargetSlot)));
  }

  if (Result != NULL) {
    Result->Changed        = !EFI_ERROR (Status);
    Result->PartitionCount = Info.AbPartitionCount;
    Result->DiskStartLba   = Primary.MyLBA;
  }

  FreePool (Entries);
  return Status;
}
