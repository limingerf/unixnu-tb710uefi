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
#include "Protocol/Tb710fuUfsBootLun.h"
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

/**
  按块设备的真实逻辑块大小（UFS 为 4096 字节）直接经 BlockIo 读取任意字节区间。
**/
STATIC
EFI_STATUS
GptReadBytes (
  IN  EFI_DISK_IO_PROTOCOL   *DiskIo OPTIONAL,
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

  (VOID)DiskIo;
  BlockSize = BlockIo->Media->BlockSize;
  if (BlockSize == 0) {
    return EFI_DEVICE_ERROR;
  }

  Start = Offset & ~((UINT64)BlockSize - 1);
  End   = (Offset + Size + BlockSize - 1) & ~((UINT64)BlockSize - 1);
  Tmp   = AllocatePool ((UINTN)(End - Start));
  if (Tmp == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = BlockIo->ReadBlocks (
                      BlockIo,
                      BlockIo->Media->MediaId,
                      DivU64x32 (Start, BlockSize),
                      (UINTN)(End - Start),
                      Tmp
                      );
  if (!EFI_ERROR (Status)) {
    CopyMem (Buffer, Tmp + (UINTN)(Offset - Start), Size);
  }
  FreePool (Tmp);
  return Status;
}

/**
  按块设备的真实逻辑块大小（UFS 为 4096 字节）直接经 BlockIo 写入任意字节区间（整块读-改-写）。
**/
STATIC
EFI_STATUS
GptWriteBytes (
  IN EFI_DISK_IO_PROTOCOL   *DiskIo OPTIONAL,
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

  (VOID)DiskIo;
  BlockSize = BlockIo->Media->BlockSize;
  if (BlockSize == 0) {
    return EFI_DEVICE_ERROR;
  }

  Start = Offset & ~((UINT64)BlockSize - 1);
  End   = (Offset + Size + BlockSize - 1) & ~((UINT64)BlockSize - 1);
  Tmp   = AllocatePool ((UINTN)(End - Start));
  if (Tmp == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = BlockIo->ReadBlocks (
                      BlockIo,
                      BlockIo->Media->MediaId,
                      DivU64x32 (Start, BlockSize),
                      (UINTN)(End - Start),
                      Tmp
                      );
  if (!EFI_ERROR (Status)) {
    CopyMem (Tmp + (UINTN)(Offset - Start), Buffer, Size);
    Status = BlockIo->WriteBlocks (
                        BlockIo,
                        BlockIo->Media->MediaId,
                        DivU64x32 (Start, BlockSize),
                        (UINTN)(End - Start),
                        Tmp
                        );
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
                     MultU64x32 (Lba, BlockIo->Media->BlockSize),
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
                     MultU64x32 (Header->PartitionEntryLBA, BlockIo->Media->BlockSize),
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
  } else if (CountA == 0) {
    Info->ActiveSlot = TB710FU_SLOT_B;
  } else if (CountB == 0) {
    Info->ActiveSlot = TB710FU_SLOT_A;
  } else {
    Info->ActiveSlot = TB710FU_SLOT_UNKNOWN;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
LocateSlotDiskHandles (
  OUT UINTN      *HandleCount,
  OUT EFI_HANDLE **Handles,
  OUT EFI_GUID   **ProtoGuid
  )
{
  EFI_STATUS  Status;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gTb710fuUfsLun4ProtocolGuid, NULL, HandleCount, Handles);
  if (!EFI_ERROR (Status) && (*HandleCount > 0)) {
    *ProtoGuid = &gTb710fuUfsLun4ProtocolGuid;
    return EFI_SUCCESS;
  }
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, HandleCount, Handles);
  if (!EFI_ERROR (Status) && (*HandleCount > 0)) {
    *ProtoGuid = &gEfiBlockIoProtocolGuid;
    return EFI_SUCCESS;
  }
  return EFI_NOT_FOUND;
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

  EFI_GUID                   *ProtoGuid;

  if (UefiSlot == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *UefiSlot = TB710FU_SLOT_UNKNOWN;

  Status = LocateSlotDiskHandles (&HandleCount, &Handles, &ProtoGuid);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Found = 0;
  for (Index = 0; Index < HandleCount; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], ProtoGuid, (VOID **)&BlockIo))) {
      continue;
    }
    if (!IsUsableDisk (BlockIo)) {
      continue;
    }
    DiskIo = NULL;
    (VOID)gBS->HandleProtocol (Handles[Index], &gEfiDiskIoProtocolGuid, (VOID **)&DiskIo);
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
      if (EFI_ERROR (GptReadBytes (DiskIo, BlockIo, MultU64x32 (Entries[EntryIndex].StartingLBA, BlockIo->Media->BlockSize),
                                   sizeof (Buffer), Buffer))) {
        continue;
      }
      //
      // 1) 裸 FV 头（偏移 0x28 为 _FVH）
      // 2) Android boot v4 封装的本 UEFI 镜像（kernel_size < 4 MiB 且 ramdisk_size == 0；
      //    原厂 Android 内核 > 15 MiB，不会误判）
      //
      if (CompareMem (Buffer + 40, "_FVH", 4) == 0) {
        Found |= (Slot == TB710FU_SLOT_A) ? 0x1 : 0x2;
      } else if (CompareMem (Buffer, "ANDROID!", 8) == 0) {
        UINT32  KernelSize  = ReadUnaligned32 ((CONST UINT32 *)(Buffer + 8));
        UINT32  RamdiskSize = ReadUnaligned32 ((CONST UINT32 *)(Buffer + 12));
        if ((KernelSize > 0) && (KernelSize < 4U * 1024U * 1024U) && (RamdiskSize == 0)) {
          Found |= (Slot == TB710FU_SLOT_A) ? 0x1 : 0x2;
        }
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
  TB710FU 上 misc 位于 UFS LUN 0，按 LUN 0 -> LUN 4 -> 通用 BlockIo 顺序查找。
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
  UINTN                      ProtoIdx;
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
  EFI_GUID                   *SearchGuids[3];

  if (Command == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  SearchGuids[0] = &gTb710fuUfsLun0ProtocolGuid;
  SearchGuids[1] = &gTb710fuUfsLun4ProtocolGuid;
  SearchGuids[2] = &gEfiBlockIoProtocolGuid;

  Found    = FALSE;
  StartLba = 0;
  Status   = EFI_NOT_FOUND;

  for (ProtoIdx = 0; ProtoIdx < ARRAY_SIZE (SearchGuids) && !Found; ProtoIdx++) {
    Handles     = NULL;
    HandleCount = 0;
    if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, SearchGuids[ProtoIdx], NULL, &HandleCount, &Handles)) ||
        (HandleCount == 0) || (Handles == NULL))
    {
      continue;
    }

    for (Index = 0; Index < HandleCount && !Found; Index++) {
      if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], SearchGuids[ProtoIdx], (VOID **)&BlockIo))) {
        continue;
      }
      if (!IsUsableDisk (BlockIo)) {
        continue;
      }
      DiskIo = NULL;
      (VOID)gBS->HandleProtocol (Handles[Index], &gEfiDiskIoProtocolGuid, (VOID **)&DiskIo);
      if (EFI_ERROR (ReadGptHeader (DiskIo, BlockIo, 1, &Header)) ||
          EFI_ERROR (ReadEntries (DiskIo, BlockIo, &Header, &Entries, &EntriesSize)))
      {
        continue;
      }
      if (!IsGptHeaderCrcValid (&Header) ||
          !IsEntriesCrcValid (&Header, Entries, EntriesSize))
      {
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
              (MultU64x32 (Entries[EntryIndex].EndingLBA - Entries[EntryIndex].StartingLBA + 1, BlockIo->Media->BlockSize) < 4096))
          {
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

      Status = GptReadBytes (DiskIo, BlockIo, MultU64x32 (StartLba, BlockIo->Media->BlockSize), 4096, Buffer);
      if (!EFI_ERROR (Status)) {
        // command[32] @0, status[32] @32, recovery[768] @64
        ZeroMem (Buffer, 64 + 768);
        AsciiStrnCpyS ((CHAR8 *)Buffer, 32, Command, 31);
        if (RecoveryArgs != NULL) {
          AsciiStrnCpyS ((CHAR8 *)Buffer + 64, 768, RecoveryArgs, 767);
        }
        Status = GptWriteBytes (DiskIo, BlockIo, MultU64x32 (StartLba, BlockIo->Media->BlockSize), 4096, Buffer);
        if (!EFI_ERROR (Status) && (BlockIo->FlushBlocks != NULL)) {
          Status = BlockIo->FlushBlocks (BlockIo);
        }
      }
      FreePool (Buffer);
    }

    FreePool (Handles);
  }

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

  EFI_GUID                *ProtoGuid;

  if (Info == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (Info, sizeof (*Info));
  Info->ActiveSlot = TB710FU_SLOT_UNKNOWN;

  Status = LocateSlotDiskHandles (&HandleCount, &Handles, &ProtoGuid);
  if (EFI_ERROR (Status)) {
    return EFI_NOT_FOUND;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], ProtoGuid, (VOID **)&BlockIo);
    if (EFI_ERROR (Status)) {
      continue;
    }

    if (!IsUsableDisk (BlockIo)) {
      continue;
    }

    DiskIo = NULL;
    (VOID)gBS->HandleProtocol (Handles[Index], &gEfiDiskIoProtocolGuid, (VOID **)&DiskIo);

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
                     MultU64x32 (Backup->PartitionEntryLBA, BlockIo->Media->BlockSize),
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
                     MultU64x32 (Backup->MyLBA, BlockIo->Media->BlockSize),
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
                     MultU64x32 (Primary->PartitionEntryLBA, BlockIo->Media->BlockSize),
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
                     MultU64x32 (Primary->MyLBA, BlockIo->Media->BlockSize),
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

  // 高通 SM8650 A/B 槽位切换与重设（与实机 fastboot --set-active 对齐）：
  //   1) 目标槽 boot_<target> 为非活动 GUID 时互换 LUN 4 所有 _a/_b 分区对 GUID；
  //   2) 更新所有 _a/_b 分区对 Attributes 字节 6：
  //      - boot_<target>=0x3F (prio=3,active=1,tries=7), boot_<other>=0x3A (prio=2,active=0,tries=7)；
  //      - 其余 *_<target>=0x04 (active=1), *_<other>=0x00 (active=0)；
  //   3) 通过 UFS Query Request 将 bBootLunEn 切到目标槽（A=1, B=2）。
  {
    STATIC CONST EFI_GUID  QcomInactiveGuid = {
      0x77036CD4, 0x03D5, 0x42BB, { 0x8E, 0xD1, 0x37, 0xE5, 0xA8, 0x8B, 0xAA, 0x34 }
    };
    BOOLEAN                NeedGuidSwap;
    CHAR8                  NameA[36];
    CHAR8                  NameB[36];
    UINTN                  Peer;
    CONST CHAR8            *WantBoot;

    NeedGuidSwap = FALSE;
    WantBoot     = (WantSuffix == TB710FU_SLOT_A) ? "boot_a" : "boot_b";
    for (Index = 0; Index < Primary.NumberOfPartitionEntries; Index++) {
      if (IsZeroGuid (&Entries[Index].PartitionTypeGUID)) {
        continue;
      }
      PartitionNameToAscii (Entries[Index].PartitionName, NameA, sizeof (NameA));
      if (AsciiStrCmp (NameA, WantBoot) == 0) {
        if (CompareGuid (&Entries[Index].PartitionTypeGUID, &QcomInactiveGuid)) {
          NeedGuidSwap = TRUE;
        }
        break;
      }
    }

    for (Index = 0; Index < Primary.NumberOfPartitionEntries; Index++) {
      UINTN    Len;
      BOOLEAN  IsBootPair;

      if (IsZeroGuid (&Entries[Index].PartitionTypeGUID)) {
        continue;
      }
      PartitionNameToAscii (Entries[Index].PartitionName, NameA, sizeof (NameA));
      Len = AsciiStrLen (NameA);
      if ((Len <= 2) || (NameA[Len - 2] != '_') || (NameA[Len - 1] != 'a')) {
        continue;
      }
      IsBootPair = (AsciiStrCmp (NameA, "boot_a") == 0);

      for (Peer = 0; Peer < Primary.NumberOfPartitionEntries; Peer++) {
        if (IsZeroGuid (&Entries[Peer].PartitionTypeGUID)) {
          continue;
        }
        PartitionNameToAscii (Entries[Peer].PartitionName, NameB, sizeof (NameB));
        if ((AsciiStrLen (NameB) == Len) &&
            (AsciiStrnCmp (NameA, NameB, Len - 1) == 0) &&
            (NameB[Len - 1] == 'b'))
        {
          UINTN   ActiveIdx   = (WantSuffix == TB710FU_SLOT_A) ? Index : Peer;
          UINTN   InactiveIdx = (WantSuffix == TB710FU_SLOT_A) ? Peer : Index;
          UINT64  ActiveNew;
          UINT64  InactiveNew;

          if (NeedGuidSwap ||
              (CompareGuid (&Entries[ActiveIdx].PartitionTypeGUID, &QcomInactiveGuid) &&
               !CompareGuid (&Entries[InactiveIdx].PartitionTypeGUID, &QcomInactiveGuid)))
          {
            EFI_GUID  TmpGuid = Entries[Index].PartitionTypeGUID;
            Entries[Index].PartitionTypeGUID = Entries[Peer].PartitionTypeGUID;
            Entries[Peer].PartitionTypeGUID  = TmpGuid;
            Changed++;
          }

          ActiveNew   = (Entries[ActiveIdx].Attributes & ~(0xFFULL << 48)) | ((IsBootPair ? 0x3FULL : 0x04ULL) << 48);
          InactiveNew = (Entries[InactiveIdx].Attributes & ~(0xFFULL << 48)) | ((IsBootPair ? 0x3AULL : 0x00ULL) << 48);
          if (ActiveNew != Entries[ActiveIdx].Attributes) {
            Entries[ActiveIdx].Attributes = ActiveNew;
            Changed++;
          }
          if (InactiveNew != Entries[InactiveIdx].Attributes) {
            Entries[InactiveIdx].Attributes = InactiveNew;
            Changed++;
          }
          break;
        }
      }
    }
  }
  (VOID)Slot;

  if (DryRun) {
    DEBUG ((DEBUG_INFO, "Tb710fuSlot: [演练] 将改动 %u 项，目标槽 %s\n", Changed, Tb710fuSlotName (TargetSlot)));
    if (Result != NULL) {
      Result->Changed        = (Changed != 0);
      Result->PartitionCount = Info.AbPartitionCount;
    }
    FreePool (Entries);
    return EFI_SUCCESS;
  }

  Status = EFI_SUCCESS;
  if (Changed != 0) {
    Status = CommitGpt (DiskIo, BlockIo, &Primary, &Backup, Entries, EntriesSize);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Tb710fuSlot: 写 GPT 失败 (%r)\n", Status));
      FreePool (Entries);
      return Status;
    }
  }

  // 同步切换 UFS Boot LUN (bBootLunEn: Slot A -> LUN 1, Slot B -> LUN 2)
  {
    TB710FU_UFS_BOOT_LUN_PROTOCOL  *BootLunProto;
    UINT8                          WantBootLun;
    UINT8                          CurBootLun;

    WantBootLun = (TargetSlot == TB710FU_SLOT_A) ? 1U : 2U;
    if (!EFI_ERROR (gBS->LocateProtocol (&gTb710fuUfsBootLunProtocolGuid, NULL, (VOID **)&BootLunProto)) &&
        (BootLunProto != NULL))
    {
      CurBootLun = 0;
      if (EFI_ERROR (BootLunProto->GetBootLun (BootLunProto, &CurBootLun)) || (CurBootLun != WantBootLun)) {
        Status = BootLunProto->SetBootLun (BootLunProto, WantBootLun);
        if (EFI_ERROR (Status)) {
          DEBUG ((DEBUG_ERROR, "Tb710fuSlot: 切 UFS Boot LUN=%u 失败 (%r)\n", WantBootLun, Status));
          FreePool (Entries);
          return Status;
        }
        Changed++;
      }
    }
  }

  if (Changed == 0) {
    DEBUG ((DEBUG_INFO, "Tb710fuSlot: 槽 %s 与 Boot LUN 已是目标状态，无需写入\n", Tb710fuSlotName (TargetSlot)));
  } else {
    DEBUG ((DEBUG_INFO, "Tb710fuSlot: 已切换 %u 项到槽 %s\n", Changed, Tb710fuSlotName (TargetSlot)));
  }

  if (Result != NULL) {
    Result->Changed        = (Changed != 0);
    Result->PartitionCount = Info.AbPartitionCount;
    Result->DiskStartLba   = Primary.MyLBA;
  }

  FreePool (Entries);
  return Status;
}
