/** @file
  TB710FU A/B 槽位读写实现（GPT 属性 + CRC 重算）。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Guid/GlobalVariable.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DiskIo.h>
#include <Protocol/SimpleFileSystem.h>
#include <Uefi/UefiGpt.h>

#include "Library/Tb710fuBootSlotLib.h"
#include "Tb710fuBoard.h"

//
// 上限保护：真实 GPT 一般 128 项 x 128 字节，这里给足余量但不无限读。
//
#define MAX_GPT_ENTRIES        1024U
#define MAX_GPT_ENTRY_SIZE     512U

//
// 一次性切槽记录文件
//
#define ONESHOT_FILE           L"\\tb710fu_oneshot.txt"
#define ONESHOT_MAGIC          "TBSLOT1"
#define ONESHOT_RESTORE_MAGIC  "TBSLOT2"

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
    if ((BlockIo->Media == NULL) || BlockIo->Media->LogicalPartition) {
      continue;
    }
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiDiskIoProtocolGuid, (VOID **)&DiskIo))) {
      continue;
    }
    if (EFI_ERROR (ReadGptHeader (DiskIo, BlockIo, 1, &Header))) {
      continue;
    }
    if (EFI_ERROR (ReadEntries (DiskIo, BlockIo, &Header, &Entries, &EntriesSize))) {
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
    if ((BlockIo->Media == NULL) || BlockIo->Media->LogicalPartition) {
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

    if ((BlockIo->Media == NULL) || BlockIo->Media->LogicalPartition) {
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

//
// ------------------------- 一次性切槽记录 -------------------------
//


//
// 一次性切槽记录还需要在复位后存活：本平台的 NV 变量为内存模拟，
// 因此把同一份记录另存到任意可写 FAT 卷根目录下的 tb710fu_oneshot.txt。
// 该文件只由本固件读写，不进入任何 Android 分区。
//

/**
  从 ASCII 文本里解析一个十进制数字，跳过前导空格。
  与 AsciiStrDecimalToUintn 不同，这里不做 ASSERT，解析失败返回 FALSE。
**/
STATIC
BOOLEAN
ParseNumber (
  IN  CONST CHAR8 **Cursor,
  OUT UINTN       *Value
  )
{
  CONST CHAR8 *Text;
  UINTN       Result;

  Text = *Cursor;
  while ((*Text == ' ') || (*Text == '\t')) {
    Text++;
  }

  if ((*Text < '0') || (*Text > '9')) {
    return FALSE;
  }

  Result = 0;
  while ((*Text >= '0') && (*Text <= '9') && (Result < 100)) {
    Result = Result * 10 + (UINTN)(*Text - '0');
    Text++;
  }

  *Cursor = Text;
  *Value  = Result;
  return TRUE;
}

STATIC
EFI_STATUS
OneShotWriteText (
  IN CONST CHAR8 *Text
  )
{
  EFI_STATUS                      Status;
  EFI_HANDLE                      *Handles;
  UINTN                           HandleCount;
  UINTN                           Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL               *Root;
  EFI_FILE_PROTOCOL               *File;
  UINTN                           Size;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Size = AsciiStrLen (Text);

  for (Index = 0; Index < HandleCount; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs))) {
      continue;
    }
    if (EFI_ERROR (Fs->OpenVolume (Fs, &Root))) {
      continue;
    }

    Status = Root->Open (
                     Root,
                     &File,
                     ONESHOT_FILE,
                     EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                     0
                     );
    if (EFI_ERROR (Status)) {
      Root->Close (Root);
      continue;
    }

    Status = File->Write (File, &Size, (VOID *)Text);
    if (!EFI_ERROR (Status)) {
      Status = File->Flush (File);
    }
    File->Close (File);
    Root->Close (Root);
    FreePool (Handles);
    return Status;
  }

  FreePool (Handles);
  return EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
OneShotReadText (
  OUT CHAR8 *Buffer,
  IN  UINTN  Size
  )
{
  EFI_STATUS                      Status;
  EFI_HANDLE                      *Handles;
  UINTN                           HandleCount;
  UINTN                           Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL               *Root;
  EFI_FILE_PROTOCOL               *File;
  UINTN                           ReadSize;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs))) {
      continue;
    }
    if (EFI_ERROR (Fs->OpenVolume (Fs, &Root))) {
      continue;
    }
    if (EFI_ERROR (Root->Open (Root, &File, ONESHOT_FILE, EFI_FILE_MODE_READ, 0))) {
      Root->Close (Root);
      continue;
    }

    ZeroMem (Buffer, Size);
    ReadSize = Size - 1;
    Status   = File->Read (File, &ReadSize, Buffer);
    File->Close (File);
    Root->Close (Root);
    FreePool (Handles);

    if (EFI_ERROR (Status) || (ReadSize == 0)) {
      return EFI_NOT_FOUND;
    }
    Buffer[ReadSize] = '\0';
    return EFI_SUCCESS;
  }

  FreePool (Handles);
  return EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
OneShotSaveToFile (
  IN UINT8 TargetSlot,
  IN UINT8 PreviousSlot
  )
{
  CHAR8 Buffer[32];

  AsciiSPrint (Buffer, sizeof (Buffer), "%a %u %u", ONESHOT_MAGIC, TargetSlot, PreviousSlot);
  return OneShotWriteText (Buffer);
}

/**
  记录“已经把临时切槽写进 GPT，下次启动需还原”的状态。
**/
STATIC
EFI_STATUS
OneShotSaveRestoreToFile (
  IN UINT8 RestoreSlot
  )
{
  CHAR8 Buffer[32];

  AsciiSPrint (Buffer, sizeof (Buffer), "%a %u 0", ONESHOT_RESTORE_MAGIC, RestoreSlot);
  return OneShotWriteText (Buffer);
}

STATIC
EFI_STATUS
OneShotLoadFromFile (
  OUT UINT8 *TargetSlot,
  OUT UINT8 *PreviousSlot
  )
{
  CHAR8        Buffer[32];
  CHAR8        Magic[8];
  CONST CHAR8  *Cursor;
  UINTN        Target;
  UINTN        Previous;
  EFI_STATUS   Status;

  Status = OneShotReadText (Buffer, sizeof (Buffer));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (AsciiStrLen (Buffer) < 8) {
    return EFI_NOT_FOUND;
  }

  CopyMem (Magic, Buffer, 7);
  Magic[7] = '\0';
  if ((AsciiStrCmp (Magic, ONESHOT_MAGIC) != 0) &&
      (AsciiStrCmp (Magic, ONESHOT_RESTORE_MAGIC) != 0))
  {
    return EFI_NOT_FOUND;
  }

  Cursor = Buffer + 8;
  if (!ParseNumber (&Cursor, &Target)) {
    return EFI_NOT_FOUND;
  }
  if (!ParseNumber (&Cursor, &Previous)) {
    return EFI_NOT_FOUND;
  }

  if ((AsciiStrCmp (Magic, ONESHOT_RESTORE_MAGIC) == 0) && (Previous == 0)) {
    // TBSLOT2 <还原目标> 0：target 字段是“下次要还原到的槽”，previous 记为另一槽
    *TargetSlot   = (UINT8)((Target == TB710FU_SLOT_A) ? TB710FU_SLOT_B : TB710FU_SLOT_A);
    *PreviousSlot = (UINT8)Target;
    return EFI_SUCCESS;
  }

  if ((Target != TB710FU_SLOT_A) && (Target != TB710FU_SLOT_B)) {
    return EFI_NOT_FOUND;
  }

  *TargetSlot   = (UINT8)Target;
  *PreviousSlot = (UINT8)Previous;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
Tb710fuSlotSaveOneShot (
  IN UINT8 TargetSlot,
  IN UINT8 PreviousSlot
  )
{
  UINT8 Payload[2];

  if ((TargetSlot > TB710FU_SLOT_B) || (PreviousSlot > TB710FU_SLOT_B)) {
    return EFI_INVALID_PARAMETER;
  }

  Payload[0] = TargetSlot;
  Payload[1] = PreviousSlot;

  OneShotSaveToFile (TargetSlot, PreviousSlot);

  return gRT->SetVariable (
                TB710FU_UEFI_VARIABLE_NAME,
                &gTb710fuOneShotSlotVariableGuid,
                EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_RUNTIME_ACCESS,
                sizeof (Payload),
                Payload
                );
}

EFI_STATUS
EFIAPI
Tb710fuSlotLoadOneShot (
  OUT UINT8 *TargetSlot,
  OUT UINT8 *PreviousSlot
  )
{
  EFI_STATUS  Status;
  UINT8       Payload[2];
  UINTN       Size;

  if ((TargetSlot == NULL) || (PreviousSlot == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Size   = sizeof (Payload);
  Status = gRT->GetVariable (
                  TB710FU_UEFI_VARIABLE_NAME,
                  &gTb710fuOneShotSlotVariableGuid,
                  NULL,
                  &Size,
                  Payload
                  );
  if (EFI_ERROR (Status) || (Size != 2)) {
    return OneShotLoadFromFile (TargetSlot, PreviousSlot);
  }

  if ((Payload[0] != TB710FU_SLOT_A) && (Payload[0] != TB710FU_SLOT_B)) {
    return EFI_NOT_FOUND;
  }

  *TargetSlot   = Payload[0];
  *PreviousSlot = Payload[1];
  return EFI_SUCCESS;
}

/**
  在启动早期消费一次性切槽记录（两阶段状态机）。

  文件里的状态：
    TBSLOT1 <目标> <原槽>   —— 已登记，尚未写进 GPT
    TBSLOT2 <原槽> 0        —— 已写进 GPT，等下一次启动还原

  本函数在 DXE 早期调用：
    - 见 TBSLOT1：把 GPT 活动槽改成目标槽，接着改写为 TBSLOT2；
    - 见 TBSLOT2：把 GPT 活动槽还原，删掉记录。
  这样“临时切槽”正好生效一次，且不需要依赖掉电即失的模拟 NV 变量。
**/
EFI_STATUS
EFIAPI
Tb710fuSlotOneShotConsume (
  VOID
  )
{
  CHAR8        Buffer[32];
  CONST CHAR8  *Cursor;
  CHAR8        Magic[8];
  UINTN        First;
  UINTN        Second;
  EFI_STATUS   Status;

  Status = OneShotReadText (Buffer, sizeof (Buffer));
  if (EFI_ERROR (Status)) {
    return EFI_NOT_FOUND;
  }

  if (AsciiStrLen (Buffer) < 8) {
    return EFI_NOT_FOUND;
  }

  CopyMem (Magic, Buffer, 7);
  Magic[7] = '\0';

  Cursor = Buffer + 8;
  if (!ParseNumber (&Cursor, &First) || !ParseNumber (&Cursor, &Second)) {
    return EFI_NOT_FOUND;
  }

  if (AsciiStrCmp (Magic, ONESHOT_MAGIC) == 0) {
    if (First > TB710FU_SLOT_B) {
      return EFI_INVALID_PARAMETER;
    }

    Status = Tb710fuSlotSetActive ((UINT8)First, FALSE, NULL);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Tb710fuSlot: 临时切槽写入失败 (%r)，保留原槽\n", Status));
      return Status;
    }

    OneShotSaveRestoreToFile ((UINT8)Second);
    DEBUG ((DEBUG_INFO, "Tb710fuSlot: 临时切到槽 %u，下次启动还原到槽 %u\n", First, Second));
    return EFI_SUCCESS;
  }

  if (AsciiStrCmp (Magic, ONESHOT_RESTORE_MAGIC) == 0) {
    if (First > TB710FU_SLOT_B) {
      return EFI_INVALID_PARAMETER;
    }

    Status = Tb710fuSlotSetActive ((UINT8)First, FALSE, NULL);
    Tb710fuSlotClearOneShot ();
    DEBUG ((DEBUG_INFO, "Tb710fuSlot: 已还原活动槽到 %u\n", First));
    return Status;
  }

  return EFI_NOT_FOUND;
}

EFI_STATUS
EFIAPI
Tb710fuSlotClearOneShot (
  VOID
  )
{
  EFI_HANDLE                      *Handles;
  UINTN                           HandleCount;
  UINTN                           Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL               *Root;
  EFI_FILE_PROTOCOL               *File;
  EFI_STATUS                      Status;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (!EFI_ERROR (Status)) {
    for (Index = 0; Index < HandleCount; Index++) {
      if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs))) {
        continue;
      }
      if (EFI_ERROR (Fs->OpenVolume (Fs, &Root))) {
        continue;
      }
      if (!EFI_ERROR (Root->Open (Root, &File, ONESHOT_FILE, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
        File->Delete (File);
      }
      Root->Close (Root);
    }
    FreePool (Handles);
  }

  return gRT->SetVariable (
                TB710FU_UEFI_VARIABLE_NAME,
                &gTb710fuOneShotSlotVariableGuid,
                EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_RUNTIME_ACCESS,
                0,
                NULL
                );
}
