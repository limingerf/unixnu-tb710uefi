/** @file
  TB710FU 现代 UEFI 多系统菜单渲染引擎接口（3200x2000 抗锯齿自绘 UI）。

  纯图形渲染模块，无硬件协议依赖，既可由 Tb710fuMenu.c 在 UEFI 下调用，
  也可在宿主机直接编译渲染 PNG 预览验证排版与视觉效果。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_MENU_UI_H_
#define TB710FU_MENU_UI_H_

#ifndef TB710FU_HOST_PREVIEW
#include <Uefi.h>
#endif

typedef enum {
  UI_ICON_UNIXNU = 0,
  UI_ICON_ANDROID,
  UI_ICON_FASTBOOT,
  UI_ICON_RECOVERY,
  UI_ICON_TOOLS,
  UI_ICON_REBOOT,
  UI_ICON_FASTBOOTD,
  UI_ICON_EDL,
  UI_ICON_RESET_SLOT,
  UI_ICON_SYSINFO,
  UI_ICON_SERIAL,
  UI_ICON_SHUTDOWN
} TB710FU_UI_ICON;

typedef enum {
  UI_STATUS_READY = 0,
  UI_STATUS_DIM,
  UI_STATUS_WARN,
  UI_STATUS_DANGER
} TB710FU_UI_STATUS_TONE;

typedef struct {
  CONST CHAR16            *Title;
  CONST CHAR16            *Subtitle;
  TB710FU_UI_ICON         Icon;
  UINT32                  IconColor;
  TB710FU_UI_STATUS_TONE  Tone;
  BOOLEAN                 Available;
} TB710FU_UI_CARD;

typedef struct {
  UINT32    *Fb;         // 目标显存（GOP FrameBuffer）
  UINT32    *ShadowFb;   // 可选 WRITE_BACK 离屏缓冲（NULL 时直接写显存）
  UINTN     Stride;      // 显存行跨度（像素）
  UINT32    Width;
  UINT32    Height;
  BOOLEAN   BgrOrder;    // TRUE = RGBX（需交换 R/B）；FALSE = BGRX（小端 0x00RRGGBB）
} TB710FU_UI_SURFACE;

typedef struct {
  CHAR16    TopLeft[128];
  BOOLEAN   HasBattery;
  UINT8     BatteryPercent;
  UINT32    BatteryMv;
  BOOLEAN   BatteryCharging;
  BOOLEAN   BatteryFull;
  UINT32    SecondsLeft;          // 0xFFFFFFFF 表示已暂停自动启动
  CHAR16    DefaultLabel[48];
  UINT8     ActivePage;           // 0 = 启动菜单, 1 = 高级工具
  UINTN     SelectedIndex;        // 0..5 = 卡片；6 = 顶部切换/返回标签（仅页 1 键控用）
  TB710FU_UI_CARD  Cards[6];
} TB710FU_UI_STATE;

typedef struct {
  CHAR16    Label[40];
  CHAR16    Value[96];
  UINT32    ValueColor;
} TB710FU_UI_INFO_ROW;

typedef struct {
  INT32  X;
  INT32  Y;
  INT32  W;
  INT32  H;
} TB710FU_UI_RECT;

//
// 颜色常量（0x00RRGGBB）
//
#define UI_COLOR_BG_TOP        0x00171B22U
#define UI_COLOR_BG_BOTTOM     0x000E1116U
#define UI_COLOR_ACCENT        0x004DA3FFU
#define UI_COLOR_ACCENT_SOFT   0x0064B5FFU
#define UI_COLOR_TEXT          0x00F3F6FAU
#define UI_COLOR_SUBTEXT       0x0093A0B3U
#define UI_COLOR_MUTED         0x00687487U
#define UI_COLOR_OK            0x003DDC84U
#define UI_COLOR_CYAN          0x0038D9E8U
#define UI_COLOR_INDIGO        0x007B9BFFU
#define UI_COLOR_WARN          0x00F2B450U
#define UI_COLOR_CORAL         0x00F4A574U
#define UI_COLOR_DANGER        0x00F87171U

//
// 布局查询（供触摸命中测试复用，保证绘制与点击区域完全一致）
//
VOID
UiGetCardRect (
  IN  CONST TB710FU_UI_SURFACE  *Surface,
  IN  UINTN                     Index,
  OUT TB710FU_UI_RECT           *Rect
  );

VOID
UiGetTabRect (
  IN  CONST TB710FU_UI_SURFACE  *Surface,
  IN  UINT8                     TabIndex,
  OUT TB710FU_UI_RECT           *Rect
  );

VOID
UiGetConfirmButtonRect (
  IN  CONST TB710FU_UI_SURFACE  *Surface,
  IN  BOOLEAN                   IsYesButton,
  OUT TB710FU_UI_RECT           *Rect
  );

VOID
UiGetConfirmBoxRect (
  IN  CONST TB710FU_UI_SURFACE  *Surface,
  OUT TB710FU_UI_RECT           *Rect
  );

BOOLEAN
UiRectContains (
  IN CONST TB710FU_UI_RECT  *Rect,
  IN INT32                  X,
  IN INT32                  Y
  );

//
// 渲染接口
//
VOID
UiRenderFull (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN CONST TB710FU_UI_STATE    *State
  );

VOID
UiRedrawCard (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN CONST TB710FU_UI_STATE    *State,
  IN UINTN                     Index
  );

VOID
UiRedrawTabs (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN CONST TB710FU_UI_STATE    *State
  );

VOID
UiRedrawTopBar (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN CONST TB710FU_UI_STATE    *State
  );

VOID
UiRenderConfirm (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN CONST CHAR16              *Title,
  IN CONST CHAR16              *Question,
  IN CONST CHAR16              *Detail,
  IN BOOLEAN                   DangerYes,
  IN BOOLEAN                   YesSelected
  );

VOID
UiRenderInfoModal (
  IN CONST TB710FU_UI_SURFACE   *Surface,
  IN CONST CHAR16               *Title,
  IN CONST TB710FU_UI_INFO_ROW  *Rows,
  IN UINTN                      RowCount,
  IN CONST CHAR16               *FooterHint
  );

VOID
UiRenderToast (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN CONST CHAR16              *Text,
  IN UINT32                    AccentColor
  );

#endif // TB710FU_MENU_UI_H_
