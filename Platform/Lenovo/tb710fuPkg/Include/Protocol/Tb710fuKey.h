/** @file
  TB710FU 物理按键协议。

  平板上只有三个物理键：电源、音量上、音量下。三者都由 PMIC 采样
  （电源键在 PMK8550 的 PON 状态里，音量上在 PM8550 的 GPIO6），
  所以按键驱动走 SPMI 只读，不配置 PMIC 寄存器。

  为了让中文界面在 ConSplitter 尚未接管时也能用，驱动同时发布本协议，
  菜单直接轮询它，而不是依赖 ConIn。

  版权: SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_KEY_PROTOCOL_H_
#define TB710FU_KEY_PROTOCOL_H_

#include <Uefi.h>

typedef struct {
  BOOLEAN  Power;         // 电源键按下
  BOOLEAN  VolumeUp;      // 音量上按下
  BOOLEAN  VolumeDown;    // 音量下按下
  UINT32   Sequence;      // 任一状态变化时自增，供界面判断边沿
} TB710FU_KEY_STATE;

typedef struct _TB710FU_KEY_PROTOCOL TB710FU_KEY_PROTOCOL;

typedef EFI_STATUS
(EFIAPI *TB710FU_KEY_POLL)(
  IN  TB710FU_KEY_PROTOCOL *This,
  OUT TB710FU_KEY_STATE    *State
  );

struct _TB710FU_KEY_PROTOCOL {
  TB710FU_KEY_POLL    Poll;
  UINT32              PollIntervalMs;   // 建议轮询间隔
};

extern EFI_GUID  gTb710fuKeyProtocolGuid;

#endif // TB710FU_KEY_PROTOCOL_H_
