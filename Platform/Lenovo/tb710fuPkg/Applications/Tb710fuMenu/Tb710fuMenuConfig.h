/** @file
  TB710FU 菜单配置（UniXNU unixnu.toml 子集）。

  只解析菜单需要的字段，不实现完整 TOML：
    [boot] timeout / default
    [[entry]] id / title / type / action / path / enabled

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_MENU_CONFIG_H_
#define TB710FU_MENU_CONFIG_H_

#include <Uefi.h>

#define TB710FU_MENU_MAX_ITEMS  12

typedef enum {
  TB710FU_ACTION_BOOT = 0,
  TB710FU_ACTION_PERMANENT,
  TB710FU_ACTION_FASTBOOTD,
  TB710FU_ACTION_FASTBOOT,
  TB710FU_ACTION_RECOVERY,
  TB710FU_ACTION_EDL,
  TB710FU_ACTION_SLOT_INFO,
  TB710FU_ACTION_RESET_SLOT,
  TB710FU_ACTION_CDC,
  TB710FU_ACTION_REBOOT,
  TB710FU_ACTION_SHUTDOWN,
} TB710FU_MENU_ACTION;

typedef struct {
  CHAR8               Id[32];
  CHAR16              Title[64];
  CHAR16              Sub[96];
  TB710FU_MENU_ACTION Action;
} TB710FU_MENU_ITEM;

typedef struct {
  BOOLEAN            Found;
  BOOLEAN            HasTimeout;
  INT32              Timeout;
  CHAR8              DefaultId[32];
  UINTN              Count;
  TB710FU_MENU_ITEM Items[TB710FU_MENU_MAX_ITEMS];
} TB710FU_MENU_CONFIG;

/**
  从任意已发布的 SimpleFileSystem 卷读取 \EFI\UniXNU\unixnu.toml。
  未找到或解析失败时 Found=FALSE，调用方使用内置菜单。
**/
EFI_STATUS
EFIAPI
Tb710fuMenuLoadConfig (
  OUT TB710FU_MENU_CONFIG  *Config
  );

/**
  内置默认项（配置缺失时使用）。
**/
VOID
EFIAPI
Tb710fuMenuDefaultItems (
  OUT TB710FU_MENU_ITEM  *Items,
  OUT UINTN              *Count
  );

#endif // TB710FU_MENU_CONFIG_H_
