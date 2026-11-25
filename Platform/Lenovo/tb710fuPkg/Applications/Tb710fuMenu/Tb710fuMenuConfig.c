/** @file
  TB710FU 菜单配置读取（UniXNU unixnu.toml 子集）。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/FileInfo.h>

#include "Tb710fuMenuConfig.h"

#define CONFIG_PATH   L"\\EFI\\UniXNU\\unixnu.toml"
#define CONFIG_MAX    8192

STATIC CONST CHAR16  *mDefaultTitle[] = {
  L"启动系统",
  L"启动安卓",
  L"Fastbootd（A槽）",
  L"Fastboot（引导器）",
  L"Recovery（A槽）",
  L"EDL 9008",
  L"槽位与固件信息",
  L"串口诊断",
  L"重启设备",
  L"关机",
};

STATIC CONST CHAR16  *mDefaultSub[] = {
  L"继续当前启动链（UniXNU / 已安装系统）",
  L"切到安卓槽并重启；安卓开机后自动切回本固件",
  L"切 A 槽并写 BCB，重启进用户态 fastbootd",
  L"写 bootonce-bootloader，重启进 ABL fastboot",
  L"切 A 槽并写 boot-recovery，重启进恢复模式",
  L"平台专用复位进入紧急下载模式（9008）",
  L"查看活动槽、A/B 分区数与构建标记",
  L"经 CDC 输出诊断；串口可输 fastbootd 等命令",
  L"热重启，保留当前的槽位设置",
  L"断电关机，需长按电源键重新开机",
};

STATIC
BOOLEAN
IsAscii (
  IN CONST CHAR8  *Text
  )
{
  while (*Text != '\0') {
    if ((*Text < 0x20) || (*Text > 0x7E)) {
      return FALSE;
    }
    Text++;
  }
  return TRUE;
}

STATIC
VOID
CopyAscii (
  IN  CONST CHAR8  *Src,
  OUT CHAR16       *Dst,
  IN  UINTN        DstChars
  )
{
  UINTN  Index;

  for (Index = 0; (Index + 1 < DstChars) && (Src[Index] != '\0'); Index++) {
    Dst[Index] = (CHAR16)Src[Index];
  }
  Dst[Index] = L'\0';
}

STATIC
UINT8
MapAction (
  IN CONST CHAR8  *Action,
  IN CONST CHAR8  *Type,
  IN CONST CHAR8  *Id
  )
{
  if ((AsciiStrCmp (Action, "fastbootd") == 0)) {
    return TB710FU_ACTION_FASTBOOTD;
  }
  if ((AsciiStrCmp (Action, "fastboot") == 0) || (AsciiStrCmp (Action, "bootloader") == 0)) {
    return TB710FU_ACTION_FASTBOOT;
  }
  if (AsciiStrCmp (Action, "recovery") == 0) {
    return TB710FU_ACTION_RECOVERY;
  }
  if ((AsciiStrCmp (Action, "edl") == 0) || (AsciiStrCmp (Action, "9008") == 0)) {
    return TB710FU_ACTION_EDL;
  }
  if ((AsciiStrCmp (Action, "slot") == 0) || (AsciiStrCmp (Action, "info") == 0)) {
    return TB710FU_ACTION_SLOT_INFO;
  }
  if ((AsciiStrCmp (Action, "diag") == 0) || (AsciiStrCmp (Action, "cdc") == 0)) {
    return TB710FU_ACTION_CDC;
  }
  if ((AsciiStrCmp (Action, "reset") == 0) || (AsciiStrCmp (Action, "reboot") == 0)) {
    return TB710FU_ACTION_REBOOT;
  }
  if ((AsciiStrCmp (Action, "shutdown") == 0) || (AsciiStrCmp (Action, "poweroff") == 0)) {
    return TB710FU_ACTION_SHUTDOWN;
  }
  if ((AsciiStrCmp (Action, "permanent") == 0) || (AsciiStrCmp (Action, "android") == 0) ||
      (AsciiStrCmp (Action, "switch") == 0)) {
    return TB710FU_ACTION_PERMANENT;
  }
  if ((AsciiStrCmp (Action, "exit") == 0) || (AsciiStrCmp (Action, "boot") == 0)) {
    return TB710FU_ACTION_BOOT;
  }

  // 没有 action 时按 type/id 推断
  if ((AsciiStrCmp (Type, "xnu") == 0) || (AsciiStrCmp (Type, "linux") == 0) ||
      (AsciiStrCmp (Type, "efi") == 0)) {
    return TB710FU_ACTION_BOOT;
  }
  if ((AsciiStrCmp (Id, "xnu") == 0) || (AsciiStrCmp (Id, "boot") == 0) ||
      (AsciiStrCmp (Id, "system") == 0)) {
    return TB710FU_ACTION_BOOT;
  }
  if (AsciiStrCmp (Id, "android") == 0) {
    return TB710FU_ACTION_PERMANENT;
  }
  return 0xFF;
}

typedef struct {
  BOOLEAN  InEntry;
  BOOLEAN  Enabled;
  CHAR8    Id[32];
  CHAR8    Title[96];
  CHAR8    Type[24];
  CHAR8    Action[24];
  CHAR8    Path[128];
} ENTRY_STATE;

STATIC
VOID
Trim (
  IN OUT CHAR8  *Text
  )
{
  CHAR8  *Start;
  CHAR8  *End;

  Start = Text;
  while ((*Start == ' ') || (*Start == '\t')) {
    Start++;
  }
  if (Start != Text) {
    CopyMem (Text, Start, AsciiStrLen (Start) + 1);
  }
  End = Text + AsciiStrLen (Text);
  while ((End > Text) && ((End[-1] == ' ') || (End[-1] == '\t') || (End[-1] == '\r'))) {
    End--;
  }
  *End = '\0';
}

STATIC
VOID
Unquote (
  IN OUT CHAR8  *Text
  )
{
  UINTN  Len;

  Len = AsciiStrLen (Text);
  if ((Len >= 2) && (Text[0] == '"') && (Text[Len - 1] == '"')) {
    Text[Len - 1] = '\0';
    CopyMem (Text, Text + 1, Len - 1);
  }
}

STATIC
VOID
FlushEntry (
  IN OUT TB710FU_MENU_CONFIG  *Config,
  IN OUT ENTRY_STATE          *State
  )
{
  UINT8               Action;
  TB710FU_MENU_ITEM   *Item;

  if (!State->InEntry) {
    return;
  }
  State->InEntry = FALSE;
  if (!State->Enabled || (Config->Count >= TB710FU_MENU_MAX_ITEMS)) {
    return;
  }

  Action = MapAction (State->Action, State->Type, State->Id);
  if (Action == 0xFF) {
    return;
  }

  Item         = &Config->Items[Config->Count];
  Item->Action = (TB710FU_MENU_ACTION)Action;
  if ((State->Title[0] != '\0') && IsAscii (State->Title)) {
    CopyAscii (State->Title, Item->Title, ARRAY_SIZE (Item->Title));
  } else {
    UnicodeSPrint (Item->Title, sizeof (Item->Title), L"%s", mDefaultTitle[Action]);
  }
  if ((State->Path[0] != '\0') && IsAscii (State->Path)) {
    CopyAscii (State->Path, Item->Sub, ARRAY_SIZE (Item->Sub));
  } else {
    UnicodeSPrint (Item->Sub, sizeof (Item->Sub), L"%s", mDefaultSub[Action]);
  }
  Config->Count++;
}

EFI_STATUS
EFIAPI
Tb710fuMenuLoadConfig (
  OUT TB710FU_MENU_CONFIG  *Config
  )
{
  EFI_STATUS                    Status;
  EFI_HANDLE                    *Handles;
  UINTN                         HandleCount;
  UINTN                         Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL             *Root;
  EFI_FILE_PROTOCOL             *File;
  EFI_FILE_INFO                 *Info;
  UINTN                         InfoSize;
  CHAR8                         *Buffer;
  UINTN                         Size;
  CHAR8                         *Line;
  CHAR8                         *Next;
  CHAR8                         *Eq;
  CHAR8                         Key[64];
  CHAR8                         Value[160];
  ENTRY_STATE                   Entry;
  BOOLEAN                       InBoot;

  ZeroMem (Config, sizeof (*Config));
  Config->HasTimeout = FALSE;
  Config->Timeout    = 0;

  Buffer = AllocateZeroPool (CONFIG_MAX);
  if (Buffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    FreePool (Buffer);
    return Status;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
    if (EFI_ERROR (Status)) {
      continue;
    }
    Status = Fs->OpenVolume (Fs, &Root);
    if (EFI_ERROR (Status)) {
      continue;
    }
    Status = Root->Open (Root, &File, CONFIG_PATH, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR (Status)) {
      Root->Close (Root);
      continue;
    }

    InfoSize = sizeof (EFI_FILE_INFO) + 512;
    Info     = AllocatePool (InfoSize);
    if (Info == NULL) {
      File->Close (File);
      Root->Close (Root);
      continue;
    }
    Status = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info);
    if (EFI_ERROR (Status) || (Info->FileSize >= CONFIG_MAX)) {
      FreePool (Info);
      File->Close (File);
      Root->Close (Root);
      continue;
    }

    Size = (UINTN)Info->FileSize;
    Status = File->Read (File, &Size, Buffer);
    FreePool (Info);
    File->Close (File);
    Root->Close (Root);
    if (EFI_ERROR (Status)) {
      continue;
    }
    Buffer[Size] = '\0';
    Config->Found = TRUE;
    break;
  }
  FreePool (Handles);

  if (!Config->Found) {
    FreePool (Buffer);
    return EFI_NOT_FOUND;
  }

  ZeroMem (&Entry, sizeof (Entry));
  Entry.Enabled = TRUE;
  InBoot        = FALSE;

  for (Line = Buffer; Line != NULL; ) {
    Next = Line;
    while ((*Next != '\0') && (*Next != '\n')) {
      Next++;
    }
    if (*Next == '\n') {
      *Next = '\0';
      Next++;
    } else {
      Next = NULL;
    }

    Trim (Line);
    if ((Line[0] == '\0') || (Line[0] == '#')) {
      Line = Next;
      continue;
    }

    if (AsciiStrCmp (Line, "[boot]") == 0) {
      FlushEntry (Config, &Entry);
      InBoot = TRUE;
      Line   = Next;
      continue;
    }
    if (AsciiStrCmp (Line, "[[entry]]") == 0) {
      FlushEntry (Config, &Entry);
      ZeroMem (&Entry, sizeof (Entry));
      Entry.Enabled = TRUE;
      Entry.InEntry = TRUE;
      InBoot        = FALSE;
      Line          = Next;
      continue;
    }
    if ((Line[0] == '[') && (Line[1] == '[')) {
      FlushEntry (Config, &Entry);
      InBoot = FALSE;
      Line   = Next;
      continue;
    }
    if ((Line[0] == '[') && (Line[1] != '[')) {
      FlushEntry (Config, &Entry);
      InBoot = FALSE;
      Line   = Next;
      continue;
    }

    Eq = Line;
    while ((*Eq != '\0') && (*Eq != '=')) {
      Eq++;
    }
    if (*Eq != '=') {
      Line = Next;
      continue;
    }
    *Eq = '\0';
    Trim (Line);
    CopyMem (Key, Line, MIN (AsciiStrLen (Line) + 1, sizeof (Key)));
    Trim (Eq + 1);
    CopyMem (Value, Eq + 1, MIN (AsciiStrLen (Eq + 1) + 1, sizeof (Value)));
    Unquote (Value);

    if (InBoot) {
      if (AsciiStrCmp (Key, "timeout") == 0) {
        if (Value[0] == '-') {
          Config->Timeout = -(INT32)AsciiStrDecimalToUint64 (Value + 1);
        } else {
          Config->Timeout = (INT32)AsciiStrDecimalToUint64 (Value);
        }
        Config->HasTimeout = TRUE;
      } else if (AsciiStrCmp (Key, "default") == 0) {
        CopyMem (Config->DefaultId, Value, MIN (AsciiStrLen (Value) + 1, sizeof (Config->DefaultId)));
      }
    } else if (Entry.InEntry) {
      if (AsciiStrCmp (Key, "id") == 0) {
        CopyMem (Entry.Id, Value, MIN (AsciiStrLen (Value) + 1, sizeof (Entry.Id)));
      } else if (AsciiStrCmp (Key, "title") == 0) {
        CopyMem (Entry.Title, Value, MIN (AsciiStrLen (Value) + 1, sizeof (Entry.Title)));
      } else if (AsciiStrCmp (Key, "type") == 0) {
        CopyMem (Entry.Type, Value, MIN (AsciiStrLen (Value) + 1, sizeof (Entry.Type)));
      } else if (AsciiStrCmp (Key, "action") == 0) {
        CopyMem (Entry.Action, Value, MIN (AsciiStrLen (Value) + 1, sizeof (Entry.Action)));
      } else if (AsciiStrCmp (Key, "path") == 0) {
        CopyMem (Entry.Path, Value, MIN (AsciiStrLen (Value) + 1, sizeof (Entry.Path)));
      } else if (AsciiStrCmp (Key, "enabled") == 0) {
        Entry.Enabled = (AsciiStrCmp (Value, "false") != 0) && (AsciiStrCmp (Value, "0") != 0);
      }
    }

    Line = Next;
  }
  FlushEntry (Config, &Entry);

  FreePool (Buffer);
  return EFI_SUCCESS;
}

VOID
EFIAPI
Tb710fuMenuDefaultItems (
  OUT TB710FU_MENU_ITEM  *Items,
  OUT UINTN              *Count
  )
{
  UINTN  Index;

  for (Index = 0; Index < 10; Index++) {
    UnicodeSPrint (Items[Index].Title, sizeof (Items[Index].Title), L"%s", mDefaultTitle[Index]);
    UnicodeSPrint (Items[Index].Sub, sizeof (Items[Index].Sub), L"%s", mDefaultSub[Index]);
    Items[Index].Action = (TB710FU_MENU_ACTION)Index;
  }
  *Count = 10;
}
