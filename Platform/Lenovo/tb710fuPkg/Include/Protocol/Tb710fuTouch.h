/** @file
  TB710FU 触控设备协议（NT36532 over SPI4）。

  该协议只提供“当前触点状态”的轮询读取，供自有中文界面导航使用：
  菜单按固定节奏调用 Poll()，把按压边沿解释成“确定”，把滑动作成上下移动。
  这样即使没有键盘，平板也能独立操作 UEFI 菜单。

  版权: SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_TOUCH_PROTOCOL_H_
#define TB710FU_TOUCH_PROTOCOL_H_

#include <Uefi.h>

typedef struct {
  UINT32   MaxX;        // 面板横向像素
  UINT32   MaxY;        // 面板纵向像素
  UINT32   X;           // 当前主触点 X（像素）
  UINT32   Y;           // 当前主触点 Y（像素）
  BOOLEAN  Down;        // 是否有手指按下
  UINT8    Points;      // 有效触点数量
} TB710FU_TOUCH_STATE;

typedef struct _TB710FU_TOUCH_PROTOCOL TB710FU_TOUCH_PROTOCOL;

/**
  轮询一次触控控制器并刷新状态。

  @param[in]  This   协议实例。
  @param[out] State  触点状态。

  @retval EFI_SUCCESS        读取成功（无论是否有手指）。
  @retval EFI_NOT_READY      控制器未就绪。
  @retval EFI_DEVICE_ERROR   SPI 传输失败。
**/
typedef EFI_STATUS
(EFIAPI *TB710FU_TOUCH_POLL)(
  IN  TB710FU_TOUCH_PROTOCOL *This,
  OUT TB710FU_TOUCH_STATE    *State
  );

struct _TB710FU_TOUCH_PROTOCOL {
  TB710FU_TOUCH_POLL    Poll;
  UINT32                MaxX;
  UINT32                MaxY;
  CHAR16                *ControllerName;
  CHAR16                *FirmwareName;
};

extern EFI_GUID  gTb710fuTouchProtocolGuid;

#endif // TB710FU_TOUCH_PROTOCOL_H_
