/** @file
  TB710FU UFS Boot LUN (bBootLunEn, Attribute 0x00) 读写协议。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_UFS_BOOT_LUN_PROTOCOL_H_
#define TB710FU_UFS_BOOT_LUN_PROTOCOL_H_

#include <Uefi.h>

typedef struct _TB710FU_UFS_BOOT_LUN_PROTOCOL TB710FU_UFS_BOOT_LUN_PROTOCOL;

typedef
EFI_STATUS
(EFIAPI *TB710FU_UFS_GET_BOOT_LUN)(
  IN  TB710FU_UFS_BOOT_LUN_PROTOCOL  *This,
  OUT UINT8                          *BootLun
  );

typedef
EFI_STATUS
(EFIAPI *TB710FU_UFS_SET_BOOT_LUN)(
  IN  TB710FU_UFS_BOOT_LUN_PROTOCOL  *This,
  IN  UINT8                          BootLun
  );

struct _TB710FU_UFS_BOOT_LUN_PROTOCOL {
  TB710FU_UFS_GET_BOOT_LUN  GetBootLun;
  TB710FU_UFS_SET_BOOT_LUN  SetBootLun;
};

extern EFI_GUID gTb710fuUfsBootLunProtocolGuid;

#endif // TB710FU_UFS_BOOT_LUN_PROTOCOL_H_
