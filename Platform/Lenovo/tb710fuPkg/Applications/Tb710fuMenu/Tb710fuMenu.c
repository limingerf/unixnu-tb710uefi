/** @file
  TB710FU UEFI 中文设置界面。

  为什么自绘而不是用 UiApp/HII：
    1. EDK2 的 HII 表单依赖控制台字体，中文一律显示不出来；
    2. 平板没有键盘，交互必须适配触摸与三个物理键；
    3. 16:10 的 3200x2000 屏用文本模式排版非常难看。
  因此这里用 GOP 直接画像素，字库来自 Scripts/gen_chinese_font.py 生成的
  1bpp 点阵（只包含本界面用到的字符）。

  GUID 复用 PcdBootManagerMenuFile 的 UiApp GUID，BDS 会把它当作
  “启动菜单”自动执行；“启动系统”项返回 EFI_SUCCESS 让 BDS 继续走启动项。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Protocol/GraphicsOutput.h>
#include <Protocol/SerialIo.h>
#include <Protocol/EFIScm.h>
#include <Protocol/scm_sip_interface.h>

#include "Library/Tb710fuBootSlotLib.h"
#include "Protocol/Tb710fuBattery.h"
#include "Protocol/Tb710fuKey.h"
#include "Protocol/Tb710fuTouch.h"
#include "Protocol/Tb710fuPanelPower.h"
#include "Tb710fuFont.h"
#include "Tb710fuMenuConfig.h"

//
// 配色（GOP 为 0x00RRGGBB）
//
#define COLOR_BG        0x000E1319
#define COLOR_PANEL     0x0018212B
#define COLOR_PANEL2    0x001F2A36
#define COLOR_BORDER    0x002A3644
#define COLOR_ACCENT    0x002F81F7
#define COLOR_ACCENT_D  0x001B4FA0
#define COLOR_TEXT      0x00F2F5F8
#define COLOR_DIM       0x008FA0B2
#define COLOR_OK        0x003FBF8F
#define COLOR_WARN      0x00E8A33D
#define COLOR_DANGER    0x00E05A4F

#define LAYOUT_MARGIN      90
#define LAYOUT_HEADER_H    150
#define LAYOUT_ITEM_H      168
#define LAYOUT_ITEM_GAP    18
#define LAYOUT_LEFT_W      1720
#define LAYOUT_RIGHT_X     1860
#define LAYOUT_RIGHT_W     1250

#define ACTION_BOOT        TB710FU_ACTION_BOOT
#define ACTION_PERMANENT   TB710FU_ACTION_PERMANENT
#define ACTION_FASTBOOTD   TB710FU_ACTION_FASTBOOTD
#define ACTION_FASTBOOT    TB710FU_ACTION_FASTBOOT
#define ACTION_RECOVERY    TB710FU_ACTION_RECOVERY
#define ACTION_EDL         TB710FU_ACTION_EDL
#define ACTION_ONESHOT     TB710FU_ACTION_SLOT_INFO
#define ACTION_CDC         TB710FU_ACTION_CDC
#define ACTION_REBOOT      TB710FU_ACTION_REBOOT
#define ACTION_SHUTDOWN    TB710FU_ACTION_SHUTDOWN

STATIC TB710FU_MENU_ITEM    mDefaultItems[10];
STATIC TB710FU_MENU_CONFIG  mMenuConfig;
STATIC TB710FU_MENU_ITEM    *mItems;
STATIC UINTN                mItemCount;

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL  *mGop;
STATIC UINT32                        *mFb;
STATIC UINTN                         mStride;
STATIC UINT32                        mWidth;
STATIC UINT32                        mHeight;
STATIC BOOLEAN                       mBgrOrder;

STATIC TB710FU_KEY_PROTOCOL    *mKeys;
STATIC TB710FU_TOUCH_PROTOCOL  *mTouch;
STATIC TB710FU_BATTERY_PROTOCOL *mBattery;
STATIC TB710FU_PANEL_POWER_PROTOCOL *mPanelPower;
STATIC EFI_SERIAL_IO_PROTOCOL  *mSerial;

STATIC UINTN    mSelected;
STATIC UINTN    mDefaultIndex;
STATIC TB710FU_MENU_ACTION mDefaultAction;
STATIC UINT8    mSerialLine[64];
STATIC UINTN    mSerialLineLen;
STATIC EFI_EVENT mSerialTimer;
STATIC BOOLEAN  mSerialPolling;

STATIC VOID SerialPrint (IN CHAR8 *Text);
STATIC VOID DoCdcTest (VOID);
STATIC EFI_STATUS DoSlotSwitch (VOID);

STATIC
UINT32
MenuItemHeight (
  VOID
  )
{
  UINT32  Available;
  UINT32  Height;

  if (mHeight <= 360) {
    return 120;
  }
  if (mItemCount == 0) {
    return 120;
  }
  Available = mHeight - 220U - 140U - (UINT32)(mItemCount - 1) * LAYOUT_ITEM_GAP;
  Height    = Available / (UINT32)mItemCount;
  if (Height > LAYOUT_ITEM_H) {
    Height = LAYOUT_ITEM_H;
  }
  if (Height < 100) {
    Height = 100;
  }
  return Height;
}
STATIC TB710FU_SLOT_INFO  mSlotInfo;
STATIC BOOLEAN  mSlotOk;

//
// ------------------------- 基础绘制 -------------------------
//
STATIC
VOID
PutPixel (
  IN UINT32 X,
  IN UINT32 Y,
  IN UINT32 Color
  )
{
  if ((X >= mWidth) || (Y >= mHeight)) {
    return;
  }
  if (mBgrOrder) {
    Color = ((Color & 0x00FF0000) >> 16) | (Color & 0x0000FF00) | ((Color & 0x000000FF) << 16);
  }
  mFb[Y * mStride + X] = Color;
}

STATIC
VOID
FillRect (
  IN UINT32 X,
  IN UINT32 Y,
  IN UINT32 W,
  IN UINT32 H,
  IN UINT32 Color
  )
{
  UINT32  Row;
  UINT32  Col;

  if (mBgrOrder) {
    Color = ((Color & 0x00FF0000) >> 16) | (Color & 0x0000FF00) | ((Color & 0x000000FF) << 16);
  }

  for (Row = 0; Row < H; Row++) {
    UINT32 Yy = Y + Row;
    if (Yy >= mHeight) {
      break;
    }
    for (Col = 0; Col < W; Col++) {
      UINT32 Xx = X + Col;
      if (Xx >= mWidth) {
        break;
      }
      mFb[Yy * mStride + Xx] = Color;
    }
  }
}

STATIC
VOID
FrameRect (
  IN UINT32 X,
  IN UINT32 Y,
  IN UINT32 W,
  IN UINT32 H,
  IN UINT32 Thickness,
  IN UINT32 Color
  )
{
  FillRect (X, Y, W, Thickness, Color);
  FillRect (X, Y + H - Thickness, W, Thickness, Color);
  FillRect (X, Y, Thickness, H, Color);
  FillRect (X + W - Thickness, Y, Thickness, H, Color);
}

STATIC
UINT32
DecodeUtf8 (
  IN  CONST CHAR8  *Text,
  OUT UINT32       *Consumed
  )
{
  UINT8 Lead = (UINT8)Text[0];

  if (Lead < 0x80) {
    *Consumed = 1;
    return Lead;
  }
  if ((Lead & 0xE0) == 0xC0) {
    *Consumed = 2;
    return ((UINT32)(Lead & 0x1F) << 6) | ((UINT32)Text[1] & 0x3F);
  }
  if ((Lead & 0xF0) == 0xE0) {
    *Consumed = 3;
    return ((UINT32)(Lead & 0x0F) << 12) | (((UINT32)Text[1] & 0x3F) << 6) | ((UINT32)Text[2] & 0x3F);
  }
  if ((Lead & 0xF8) == 0xF0) {
    *Consumed = 4;
    return ((UINT32)(Lead & 0x07) << 18) | (((UINT32)Text[1] & 0x3F) << 12) |
           (((UINT32)Text[2] & 0x3F) << 6) | ((UINT32)Text[3] & 0x3F);
  }

  *Consumed = 1;
  return '?';
}

STATIC
BOOLEAN
Utf16ToUtf8 (
  IN  CONST CHAR16  *Text,
  OUT CHAR8         *Out,
  IN  UINTN         OutSize
  )
{
  UINTN   Index;
  UINTN   Pos;

  Pos = 0;
  for (Index = 0; Text[Index] != 0; Index++) {
    UINT32 Code = Text[Index];

    if ((Code >= 0xD800) && (Code <= 0xDBFF) && (Text[Index + 1] != 0)) {
      Code = 0x10000 + ((Code - 0xD800) << 10) + (((UINT32)Text[Index + 1] - 0xDC00) & 0x3FF);
      Index++;
    }

    if (Code < 0x80) {
      if (Pos + 1 >= OutSize) {
        return FALSE;
      }
      Out[Pos++] = (CHAR8)Code;
    } else if (Code < 0x800) {
      if (Pos + 2 >= OutSize) {
        return FALSE;
      }
      Out[Pos++] = (CHAR8)(0xC0 | (Code >> 6));
      Out[Pos++] = (CHAR8)(0x80 | (Code & 0x3F));
    } else if (Code < 0x10000) {
      if (Pos + 3 >= OutSize) {
        return FALSE;
      }
      Out[Pos++] = (CHAR8)(0xE0 | (Code >> 12));
      Out[Pos++] = (CHAR8)(0x80 | ((Code >> 6) & 0x3F));
      Out[Pos++] = (CHAR8)(0x80 | (Code & 0x3F));
    } else {
      if (Pos + 4 >= OutSize) {
        return FALSE;
      }
      Out[Pos++] = (CHAR8)(0xF0 | (Code >> 18));
      Out[Pos++] = (CHAR8)(0x80 | ((Code >> 12) & 0x3F));
      Out[Pos++] = (CHAR8)(0x80 | ((Code >> 6) & 0x3F));
      Out[Pos++] = (CHAR8)(0x80 | (Code & 0x3F));
    }
  }

  if (Pos >= OutSize) {
    return FALSE;
  }
  Out[Pos] = 0;
  return TRUE;
}

STATIC
CONST TB710FU_GLYPH *
FindGlyph (
  IN CONST TB710FU_GLYPH  *Table,
  IN UINT32               Count,
  IN UINT32               Codepoint
  )
{
  UINT32  Low;
  UINT32  High;
  UINT32  Mid;

  Low  = 0;
  High = Count;
  while (Low < High) {
    Mid = (Low + High) / 2;
    if (Table[Mid].Codepoint == Codepoint) {
      return &Table[Mid];
    }
    if (Table[Mid].Codepoint < Codepoint) {
      Low = Mid + 1;
    } else {
      High = Mid;
    }
  }

  return NULL;
}

STATIC
VOID
DrawGlyph (
  IN CONST TB710FU_GLYPH  *Glyph,
  IN CONST UINT8          *Bitmap,
  IN UINT32               X,
  IN UINT32               Y,
  IN UINT32               Color
  )
{
  UINT32 RowBytes;
  UINT32 Row;
  UINT32 Col;

  RowBytes = (Glyph->Width + 7) / 8;
  for (Row = 0; Row < Glyph->Height; Row++) {
    UINT32 Yy = Y + (UINT32)(Glyph->BearingY) + Row;
    CONST UINT8 *Line = Bitmap + Glyph->BitmapOffset + Row * RowBytes;
    for (Col = 0; Col < Glyph->Width; Col++) {
      if ((Line[Col / 8] & (0x80 >> (Col % 8))) != 0) {
        PutPixel (X + (UINT32)Glyph->BearingX + Col, Yy, Color);
      }
    }
  }
}

typedef enum {
  FONT_BODY = 0,
  FONT_TITLE
} FONT_KIND;

STATIC
UINT32
TextWidth (
  IN CONST CHAR16  *Text,
  IN FONT_KIND     Kind
  )
{
  CHAR8  Buffer[256];
  UINTN  Pos;
  UINT32 Total;

  if (!Utf16ToUtf8 (Text, Buffer, sizeof (Buffer))) {
    return 0;
  }

  Total = 0;
  Pos   = 0;
  while (Buffer[Pos] != 0) {
    UINT32 Consumed;
    UINT32 Code = DecodeUtf8 (Buffer + Pos, &Consumed);
    CONST TB710FU_GLYPH *Glyph = (Kind == FONT_TITLE)
                                 ? FindGlyph (gTb710fuFontTitle, TB710FU_FONT_TITLE_COUNT, Code)
                                 : FindGlyph (gTb710fuFontBody, TB710FU_FONT_BODY_COUNT, Code);
    Pos += Consumed;
    Total += (Glyph != NULL) ? Glyph->Advance : (Kind == FONT_TITLE ? 30 : 18);
  }

  return Total;
}

STATIC
VOID
DrawText (
  IN CONST CHAR16  *Text,
  IN UINT32        X,
  IN UINT32        Y,
  IN UINT32        Color,
  IN FONT_KIND     Kind
  )
{
  CHAR8  Buffer[256];
  UINTN  Pos;
  UINT32 PenX;

  if (!Utf16ToUtf8 (Text, Buffer, sizeof (Buffer))) {
    return;
  }

  PenX = X;
  Pos  = 0;
  while (Buffer[Pos] != 0) {
    UINT32 Consumed;
    UINT32 Code = DecodeUtf8 (Buffer + Pos, &Consumed);
    Pos += Consumed;

    if (Kind == FONT_TITLE) {
      CONST TB710FU_GLYPH *Glyph = FindGlyph (gTb710fuFontTitle, TB710FU_FONT_TITLE_COUNT, Code);
      if (Glyph != NULL) {
        DrawGlyph (Glyph, gTb710fuFontTitleBitmap, PenX, Y, Color);
        PenX += Glyph->Advance;
      } else {
        FrameRect (PenX, Y, 24, 40, 2, Color);
        PenX += 30;
      }
    } else {
      CONST TB710FU_GLYPH *Glyph = FindGlyph (gTb710fuFontBody, TB710FU_FONT_BODY_COUNT, Code);
      if (Glyph != NULL) {
        DrawGlyph (Glyph, gTb710fuFontBodyBitmap, PenX, Y, Color);
        PenX += Glyph->Advance;
      } else {
        FrameRect (PenX, Y, 16, 26, 1, Color);
        PenX += 20;
      }
    }
  }
}

STATIC
VOID
DrawTextRight (
  IN CONST CHAR16 *Text,
  IN UINT32       Right,
  IN UINT32       Y,
  IN UINT32       Color,
  IN FONT_KIND    Kind
  )
{
  UINT32 Width = TextWidth (Text, Kind);
  DrawText (Text, (Right > Width) ? (Right - Width) : 0, Y, Color, Kind);
}

//
// ------------------------- 界面 -------------------------
//
STATIC
VOID
DrawBatteryIcon (
  IN UINT32  X,
  IN UINT32  Y,
  IN UINT8   Percent,
  IN BOOLEAN Charging
  )
{
  UINT32 BodyW;
  UINT32 BodyH;
  UINT32 FillW;

  BodyW = 92;
  BodyH = 52;

  FrameRect (X, Y, BodyW, BodyH, 3, COLOR_DIM);
  FillRect (X + BodyW, Y + 14, 8, BodyH - 28, COLOR_DIM);   // 电池正极凸起

  FillW = (UINT32)((BodyW - 10) * Percent / 100);
  FillRect (X + 5, Y + 5, FillW, BodyH - 10,
            (Percent < 15) ? COLOR_DANGER : ((Charging) ? COLOR_OK : COLOR_ACCENT));

  if (Charging) {
    // 闪电图标：两段斜线
    UINT32 Index;
    for (Index = 0; Index < 22; Index++) {
      PutPixel (X + 44 + Index / 2, Y + 12 + Index, COLOR_TEXT);
      PutPixel (X + 52 - Index / 2, Y + 26 + Index, COLOR_TEXT);
    }
  }
}

STATIC
VOID
DrawHeader (
  )
{
  CHAR16  Line[96];
  UINT8   Percent;
  BOOLEAN Charging;
  BOOLEAN HasBattery;

  FillRect (0, 0, mWidth, LAYOUT_HEADER_H, COLOR_PANEL);
  FillRect (0, LAYOUT_HEADER_H - 4, mWidth, 4, COLOR_ACCENT_D);

  DrawText (L"联想小新 Pad Pro GT · UEFI 设置", LAYOUT_MARGIN, 42, COLOR_TEXT, FONT_TITLE);

  HasBattery = FALSE;
  Percent    = 0;
  Charging   = FALSE;
  if (mBattery != NULL) {
    TB710FU_BATTERY_INFO Info;
    if (!EFI_ERROR (mBattery->GetInfo (mBattery, &Info))) {
      HasBattery = TRUE;
      Percent    = Info.Percent;
      Charging   = (Info.ChargeState == Tb710fuChargeCharging) || (Info.ChargeState == Tb710fuChargeFull);
      UnicodeSPrint (Line, sizeof (Line), L"电池 %d%%%s", Percent,
                     (Info.ChargeState == Tb710fuChargeCharging) ? L" · 充电中" :
                     ((Info.ChargeState == Tb710fuChargeFull) ? L" · 已充满" :
                      ((Info.ChargeState == Tb710fuChargeNoAdapter) ? L" · 未接电源" : L"")));
    }
  }

  if (HasBattery) {
    DrawBatteryIcon (mWidth - LAYOUT_MARGIN - 320, 44, Percent, Charging);
    DrawTextRight (Line, mWidth - LAYOUT_MARGIN - 110, 52, COLOR_TEXT, FONT_BODY);
  } else {
    DrawTextRight (L"电池信息不可用", mWidth - LAYOUT_MARGIN, 52, COLOR_WARN, FONT_BODY);
  }
}

STATIC
VOID
DrawLeftPanel (
  IN UINTN  Selected
  )
{
  UINTN   Index;
  UINT32  X;
  UINT32  Y;
  UINT32  ItemW;
  UINT32  ItemH;
  UINT32  Gap;

  X     = LAYOUT_MARGIN;
  ItemW = LAYOUT_LEFT_W;
  ItemH = MenuItemHeight ();
  Gap   = LAYOUT_ITEM_GAP;

  for (Index = 0; Index < mItemCount; Index++) {
    BOOLEAN Hot = (Index == Selected);
    Y = 220 + (UINT32)Index * (ItemH + Gap);

    if (Hot) {
      FillRect (X, Y, ItemW, ItemH, COLOR_ACCENT_D);
      FillRect (X, Y, 12, ItemH, COLOR_ACCENT);
      FrameRect (X, Y, ItemW, ItemH, 3, COLOR_ACCENT);
      DrawText (mItems[Index].Title, X + 60, Y + 26, COLOR_TEXT, FONT_TITLE);
      DrawText (mItems[Index].Sub, X + 60, Y + ItemH - 56, COLOR_TEXT, FONT_BODY);
    } else {
      FillRect (X, Y, ItemW, ItemH, COLOR_PANEL);
      FrameRect (X, Y, ItemW, ItemH, 2, COLOR_BORDER);
      DrawText (mItems[Index].Title, X + 60, Y + 26, COLOR_TEXT, FONT_TITLE);
      DrawText (mItems[Index].Sub, X + 60, Y + ItemH - 56, COLOR_DIM, FONT_BODY);
    }
  }
}

STATIC
VOID
StatusLine (
  IN UINT32        X,
  IN UINT32        Y,
  IN CONST CHAR16  *Label,
  IN CONST CHAR16  *Value,
  IN UINT32        ValueColor
  )
{
  DrawText (Label, X, Y, COLOR_DIM, FONT_BODY);
  DrawText (Value, X + 360, Y, ValueColor, FONT_BODY);
}

STATIC
VOID
DrawRightPanel (
  )
{
  UINT32  X;
  UINT32  Y;
  CHAR16  Buffer[96];
  UINT32  LineH;
  UINT8   Other;

  X     = LAYOUT_RIGHT_X;
  Y     = 220;
  LineH = 66;

  FillRect (X, Y, LAYOUT_RIGHT_W, 1098, COLOR_PANEL);
  FrameRect (X, Y, LAYOUT_RIGHT_W, 1098, 2, COLOR_BORDER);

  DrawText (L"系统状态", X + 40, Y + 34, COLOR_TEXT, FONT_TITLE);
  FillRect (X + 40, Y + 118, LAYOUT_RIGHT_W - 80, 2, COLOR_BORDER);

  Y += 150;

  if (mSlotOk) {
    UnicodeSPrint (Buffer, sizeof (Buffer), L"%s", Tb710fuSlotName (mSlotInfo.ActiveSlot));
    StatusLine (X + 40, Y, L"当前活动槽", Buffer, COLOR_OK);
    Y += LineH;

    Other = (mSlotInfo.ActiveSlot == TB710FU_SLOT_A) ? TB710FU_SLOT_B :
            ((mSlotInfo.ActiveSlot == TB710FU_SLOT_B) ? TB710FU_SLOT_A : TB710FU_SLOT_UNKNOWN);
    UnicodeSPrint (Buffer, sizeof (Buffer), L"%s", Tb710fuSlotName (Other));
    StatusLine (X + 40, Y, L"另一槽", Buffer, COLOR_TEXT);
    Y += LineH;

    UnicodeSPrint (Buffer, sizeof (Buffer), L"%d", mSlotInfo.AbPartitionCount);
    StatusLine (X + 40, Y, L"检测到 A/B 分区", Buffer, COLOR_TEXT);
    Y += LineH;
  } else {
    StatusLine (X + 40, Y, L"槽位", L"未找到 A/B 分区表", COLOR_WARN);
    Y += LineH;
  }

  Y += 12;
  StatusLine (X + 40, Y, L"机型", L"TB710FU（骁龙 8 Gen 3）", COLOR_TEXT);
  Y += LineH;
  StatusLine (X + 40, Y, L"处理器", L"SM8650-Q-AB · 6 核", COLOR_TEXT);
  Y += LineH;

  if (mTouch != NULL) {
    UnicodeSPrint (Buffer, sizeof (Buffer), L"%s · %s",
                   (mTouch->ControllerName != NULL) ? mTouch->ControllerName : L"未知控制器",
                   (mTouch->FirmwareName != NULL) ? mTouch->FirmwareName : L"固件未知");
    StatusLine (X + 40, Y, L"触控", Buffer, COLOR_OK);
  } else {
    StatusLine (X + 40, Y, L"触控", L"未检测到控制器", COLOR_WARN);
  }
  Y += LineH;

  StatusLine (X + 40, Y, L"按键", (mKeys != NULL) ? L"SPMI 采样就绪" : L"不可用",
              (mKeys != NULL) ? COLOR_OK : COLOR_WARN);
  Y += LineH;

  StatusLine (X + 40, Y, L"USB 串口", (mSerial != NULL) ? L"已注册 CDC-ACM" : L"未启用",
              (mSerial != NULL) ? COLOR_OK : COLOR_DIM);
  Y += LineH;

  Y += 12;
  DrawText (L"提示", X + 40, Y, COLOR_DIM, FONT_BODY);
  Y += 50;
  DrawText (L"音量键上下移动，电源键确认；", X + 40, Y, COLOR_DIM, FONT_BODY);
  Y += 46;
  DrawText (L"或直接点按屏幕上的条目。", X + 40, Y, COLOR_DIM, FONT_BODY);

  //
  // 右下角版本信息
  //
  FillRect (X + 40, Y + 120, LAYOUT_RIGHT_W - 80, 2, COLOR_BORDER);
  DrawText (L"UniXNU · TB710FU UEFI", X + 40, Y + 140, COLOR_DIM, FONT_BODY);
  UnicodeSPrint (Buffer, sizeof (Buffer), L"构建 %a %a", __DATE__, __TIME__);
  DrawText (Buffer, X + 40, Y + 190, COLOR_DIM, FONT_BODY);
  DrawText (L"仅供自研测试，不含厂商闭源组件", X + 40, Y + 240, COLOR_WARN, FONT_BODY);
}

STATIC
UINT32
TimeoutLeft (
  IN UINT32  ElapsedMs,
  IN UINT32  TimeoutMs
  )
{
  if (TimeoutMs == 0) {
    return 0xFFFFFFFF;
  }
  if (ElapsedMs >= TimeoutMs) {
    return 0;
  }
  return (TimeoutMs - ElapsedMs + 999) / 1000;
}

STATIC
UINTN
ResolveDefaultIndex (
  VOID
  )
{
  UINTN  Index;

  if (mMenuConfig.DefaultId[0] != '\0') {
    for (Index = 0; Index < mItemCount; Index++) {
      if (AsciiStrCmp (mItems[Index].Id, mMenuConfig.DefaultId) == 0) {
        return Index;
      }
    }
    DEBUG ((DEBUG_WARN, "Tb710fuMenu: default=%a 没有匹配项，回退第一项\n",
            mMenuConfig.DefaultId));
  }
  return 0;
}

STATIC
VOID
DrawFooter (
  IN UINT32 SecondsLeft
  )
{
  CHAR16 Buffer[96];

  FillRect (0, mHeight - 90, mWidth, 90, COLOR_PANEL);
  FillRect (0, mHeight - 90, mWidth, 3, COLOR_ACCENT_D);

  DrawText (L"音量上/下：移动选择　电源键：确认　触屏：点选", LAYOUT_MARGIN, mHeight - 62, COLOR_DIM, FONT_BODY);

  if (SecondsLeft != 0xFFFFFFFF) {
    if (mDefaultAction == ACTION_PERMANENT) {
      UnicodeSPrint (Buffer, sizeof (Buffer), L"%d 秒后自动进入安卓", SecondsLeft);
    } else if (mDefaultAction == ACTION_BOOT) {
      UnicodeSPrint (Buffer, sizeof (Buffer), L"%d 秒后自动启动系统", SecondsLeft);
    } else {
      UnicodeSPrint (Buffer, sizeof (Buffer), L"%d 秒后自动执行", SecondsLeft);
    }
    DrawTextRight (Buffer, mWidth - LAYOUT_MARGIN, mHeight - 62, COLOR_WARN, FONT_BODY);
  } else {
    DrawTextRight (L"已暂停自动启动", mWidth - LAYOUT_MARGIN, mHeight - 62, COLOR_DIM, FONT_BODY);
  }
}

STATIC
VOID
DrawConfirm (
  IN CONST CHAR16 *Question,
  IN BOOLEAN      YesSelected
  )
{
  UINT32 BoxW;
  UINT32 BoxH;
  UINT32 X;
  UINT32 Y;
  UINT32 BtnW;
  UINT32 BtnH;

  BoxW = 1400;
  BoxH = 520;
  X    = (mWidth - BoxW) / 2;
  Y    = (mHeight - BoxH) / 2;

  FillRect (X, Y, BoxW, BoxH, COLOR_PANEL2);
  FrameRect (X, Y, BoxW, BoxH, 4, COLOR_ACCENT);

  DrawText (L"请确认", X + 60, Y + 50, COLOR_WARN, FONT_TITLE);
  DrawText (Question, X + 60, Y + 170, COLOR_TEXT, FONT_TITLE);
  DrawText (L"该操作会写入磁盘或立即重启，请谨慎选择。", X + 60, Y + 260, COLOR_DIM, FONT_BODY);

  BtnW = 380;
  BtnH = 110;

  if (YesSelected) {
    FillRect (X + 120, Y + 350, BtnW, BtnH, COLOR_DANGER);
    DrawText (L"是，执行", X + 175, Y + 372, COLOR_TEXT, FONT_TITLE);
    FillRect (X + 560, Y + 350, BtnW, BtnH, COLOR_PANEL);
    FrameRect (X + 560, Y + 350, BtnW, BtnH, 2, COLOR_BORDER);
    DrawText (L"否，返回", X + 615, Y + 372, COLOR_DIM, FONT_TITLE);
  } else {
    FillRect (X + 120, Y + 350, BtnW, BtnH, COLOR_PANEL);
    FrameRect (X + 120, Y + 350, BtnW, BtnH, 2, COLOR_BORDER);
    DrawText (L"是，执行", X + 175, Y + 372, COLOR_DIM, FONT_TITLE);
    FillRect (X + 560, Y + 350, BtnW, BtnH, COLOR_ACCENT);
    DrawText (L"否，返回", X + 615, Y + 372, COLOR_TEXT, FONT_TITLE);
  }
}

STATIC
VOID
DrawToast (
  IN CONST CHAR16 *Text,
  IN UINT32       Color
  )
{
  UINT32 W;
  UINT32 X;
  UINT32 Y;

  if (mFb == NULL) {
    return;
  }

  W = TextWidth (Text, FONT_TITLE) + 120;
  X = (mWidth - W) / 2;
  Y = mHeight - 260;

  FillRect (X, Y, W, 110, COLOR_PANEL2);
  FrameRect (X, Y, W, 110, 3, Color);
  DrawText (Text, X + 60, Y + 34, Color, FONT_TITLE);
}

//
// ------------------------- 输入 -------------------------
//
typedef struct {
  BOOLEAN  Power;
  BOOLEAN  VolumeUp;
  BOOLEAN  VolumeDown;
} EDGES;

STATIC EDGES  mLastEdges;

STATIC
VOID
PollEdges (
  OUT EDGES  *Now,
  OUT BOOLEAN *TouchTap,
  OUT UINT32  *TapX,
  OUT UINT32  *TapY
  )
{
  TB710FU_KEY_STATE   Keys;
  TB710FU_TOUCH_STATE Touch;
  STATIC BOOLEAN      LastDown = FALSE;
  STATIC UINT32       DownX   = 0;
  STATIC UINT32       DownY   = 0;

  ZeroMem (Now, sizeof (*Now));
  *TouchTap = FALSE;

  if (mKeys != NULL) {
    if (!EFI_ERROR (mKeys->Poll (mKeys, &Keys))) {
      Now->Power      = Keys.Power;
      Now->VolumeUp   = Keys.VolumeUp;
      Now->VolumeDown = Keys.VolumeDown;
    }
  }

  if (mTouch != NULL) {
    if (!EFI_ERROR (mTouch->Poll (mTouch, &Touch))) {
      if (Touch.Down) {
        DownX   = Touch.X;
        DownY   = Touch.Y;
        LastDown = TRUE;
      } else if (LastDown) {
        LastDown  = FALSE;
        *TouchTap = TRUE;
        *TapX     = DownX * mWidth / ((Touch.MaxX != 0) ? Touch.MaxX : mWidth);
        *TapY     = DownY * mHeight / ((Touch.MaxY != 0) ? Touch.MaxY : mHeight);
      }
    }
  }
}

STATIC
BOOLEAN
RisingEdge (
  IN BOOLEAN Now,
  IN BOOLEAN Before
  )
{
  return (Now && !Before);
}

/**
  把一次“电源键/触摸”解释成确认。
**/
STATIC
BOOLEAN
ConfirmPressed (
  IN CONST EDGES  *Now,
  IN BOOLEAN      TouchTap
  )
{
  return RisingEdge (Now->Power, mLastEdges.Power) || TouchTap;
}

STATIC
UINTN
HitTest (
  IN UINT32 X,
  IN UINT32 Y
  )
{
  UINTN Index;

  if ((X < LAYOUT_MARGIN) || (X > LAYOUT_MARGIN + LAYOUT_LEFT_W)) {
    return mItemCount;
  }

  for (Index = 0; Index < mItemCount; Index++) {
    UINT32 ItemH  = MenuItemHeight ();
    UINT32 Top    = 220 + (UINT32)Index * (ItemH + LAYOUT_ITEM_GAP);
    UINT32 Bottom = Top + ItemH;
    if ((Y >= Top) && (Y < Bottom)) {
      return Index;
    }
  }

  return mItemCount;
}

//
// ------------------------- 动作 -------------------------
//
STATIC
VOID
ShowSlotInfo (
  )
{
  CHAR16  Text[160];
  UINT8   Other;

  if (!mSlotOk) {
    DrawToast (L"未找到 A/B 分区表，槽位信息不可用", COLOR_DANGER);
    gBS->Stall (3000000);
    return;
  }

  Other = (mSlotInfo.ActiveSlot == TB710FU_SLOT_A) ? TB710FU_SLOT_B :
          ((mSlotInfo.ActiveSlot == TB710FU_SLOT_B) ? TB710FU_SLOT_A : TB710FU_SLOT_UNKNOWN);
  UnicodeSPrint (
    Text,
    sizeof (Text),
    L"活动槽 %s，另一槽 %s，A/B 分区 %u 个",
    Tb710fuSlotName (mSlotInfo.ActiveSlot),
    Tb710fuSlotName (Other),
    mSlotInfo.AbPartitionCount
    );
  DrawToast (Text, COLOR_TEXT);
  gBS->Stall (4000000);
}

/**
  以 boot 分区内容判定固件槽，返回安卓所在的另一槽。
  不再用 GPT 活动槽猜目标：正常部署时活动槽可能已经是安卓槽。
**/
STATIC
BOOLEAN
GetAndroidSlot (
  OUT UINT8  *AndroidSlot
  )
{
  UINT8  UefiSlot;

  if (AndroidSlot == NULL) {
    return FALSE;
  }
  *AndroidSlot = TB710FU_SLOT_UNKNOWN;

  if (EFI_ERROR (Tb710fuSlotDetectUefiSlot (&UefiSlot))) {
    return FALSE;
  }
  *AndroidSlot = (UefiSlot == TB710FU_SLOT_A) ? TB710FU_SLOT_B : TB710FU_SLOT_A;
  return TRUE;
}

/**
  校验 A 槽确实是安卓槽。fastbootd/recovery 只能落到 A 槽，
  若固件在 A 槽或 boot 分区无法判定，必须中止。
**/
STATIC
BOOLEAN
CheckAndroidSlotA (
  VOID
  )
{
  UINT8  AndroidSlot;

  if (!mSlotOk) {
    DrawToast (L"未找到 A/B 分区表，无法切到 A 槽", COLOR_DANGER);
    gBS->Stall (2500000);
    return FALSE;
  }
  if (!GetAndroidSlot (&AndroidSlot)) {
    DrawToast (L"无法判定固件槽，已中止切槽", COLOR_DANGER);
    gBS->Stall (2500000);
    return FALSE;
  }
  if (AndroidSlot != TB710FU_SLOT_A) {
    DrawToast (L"A 槽不是安卓槽，已中止切槽", COLOR_DANGER);
    gBS->Stall (2500000);
    return FALSE;
  }
  return TRUE;
}

STATIC
EFI_STATUS
SetSlotA (
  VOID
  )
{
  TB710FU_SLOT_APPLY_RESULT  Result;

  ZeroMem (&Result, sizeof (Result));
  if (EFI_ERROR (Tb710fuSlotSetActive (TB710FU_SLOT_A, FALSE, &Result))) {
    DrawToast (L"切到 A 槽失败，GPT 未被修改", COLOR_DANGER);
    gBS->Stall (2500000);
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

STATIC
VOID
ClearBcb (
  VOID
  )
{
  if (EFI_ERROR (Tb710fuBootSlotWriteBcb ("", NULL))) {
    DEBUG ((DEBUG_ERROR, "Tb710fuMenu: 切槽失败后清除 BCB 也失败\n"));
  }
}

STATIC
EFI_STATUS
BootToFastbootd (
  VOID
  )
{
  EFI_STATUS  Status;

  if (!CheckAndroidSlotA ()) {
    return EFI_NOT_FOUND;
  }
  // 先写 BCB，再改 GPT；BCB 失败时绝不留下半切换状态。
  Status = Tb710fuBootSlotWriteBcb ("boot-fastboot", NULL);
  if (EFI_ERROR (Status)) {
    DrawToast (L"写入 misc BCB 失败，未切槽", COLOR_DANGER);
    gBS->Stall (2500000);
    return Status;
  }
  Status = SetSlotA ();
  if (EFI_ERROR (Status)) {
    ClearBcb ();
    return Status;
  }
  DrawToast (L"重启进入 Fastbootd（A 槽）", COLOR_OK);
  gBS->Stall (1200000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
BootToBootloaderFastboot (
  VOID
  )
{
  EFI_STATUS  Status;

  Status = Tb710fuBootSlotWriteBcb ("bootonce-bootloader", NULL);
  if (EFI_ERROR (Status)) {
    DrawToast (L"写入 misc BCB 失败", COLOR_DANGER);
    gBS->Stall (2500000);
    return Status;
  }
  DrawToast (L"重启进入引导器 Fastboot", COLOR_OK);
  gBS->Stall (1200000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
BootToRecoveryA (
  VOID
  )
{
  EFI_STATUS  Status;

  if (!CheckAndroidSlotA ()) {
    return EFI_NOT_FOUND;
  }
  Status = Tb710fuBootSlotWriteBcb ("boot-recovery", "recovery\n");
  if (EFI_ERROR (Status)) {
    DrawToast (L"写入 misc BCB 失败，未切槽", COLOR_DANGER);
    gBS->Stall (2500000);
    return Status;
  }
  Status = SetSlotA ();
  if (EFI_ERROR (Status)) {
    ClearBcb ();
    return Status;
  }
  DrawToast (L"重启进入 Recovery（A 槽）", COLOR_OK);
  gBS->Stall (1200000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
BootToEdl (
  VOID
  )
{
  QCOM_SCM_PROTOCOL  *Scm;
  UINT64             Parameters[SCM_MAX_NUM_PARAMETERS];
  UINT64             Results[SCM_MAX_NUM_RESULTS];
  EFI_STATUS         Status;

  // APPS_DLOAD_MAGIC：与 LK reset_crashdump() 写 TZ_FORCE_DLOAD 的 magic 一致
  ZeroMem (Parameters, sizeof (Parameters));
  Parameters[0] = 0x10;
  ZeroMem (Results, sizeof (Results));

  Status = gBS->LocateProtocol (&gQcomScmProtocolGuid, NULL, (VOID **)&Scm);
  if (EFI_ERROR (Status) || (Scm == NULL) || (Scm->ScmSipSysCall == NULL)) {
    DrawToast (L"SCM 协议不可用，无法强制进入 EDL", COLOR_DANGER);
    gBS->Stall (3000000);
    return EFI_NOT_FOUND;
  }

  DrawToast (L"正在通过 SCM 强制进入 EDL", COLOR_WARN);
  gBS->Stall (500000);
  Status = Scm->ScmSipSysCall (
                   Scm,
                   TZ_FORCE_DLOAD_ID,
                   TZ_FORCE_DLOAD_ID_PARAM_ID,
                   Parameters,
                   Results
                   );
  if (EFI_ERROR (Status)) {
    //
    // 本固件链接 ArmPsciResetSystemLib：ResetPlatformSpecific() 直接 ResetCold()，
    // 忽略 "EDL" 数据。这里不能假装平台复位可用，否则只会普通重启。
    //
    DrawToast (L"SCM 拒绝 EDL 请求，留在菜单", COLOR_DANGER);
    gBS->Stall (3000000);
    return Status;
  }

  DrawToast (L"EDL 已置位，重启进入 9008", COLOR_OK);
  gBS->Stall (1200000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  return EFI_SUCCESS;
}

/**
  串口命令分发。目标动作成功后不返回（内部复位）。
**/
STATIC
VOID
SerialDispatch (
  IN CONST CHAR8  *Command
  )
{
  if ((AsciiStrCmp (Command, "help") == 0) || (AsciiStrCmp (Command, "?") == 0)) {
    SerialPrint ("commands: fastbootd | fastboot | recovery | edl | diag | slot | help\r\n");
  } else if (AsciiStrCmp (Command, "fastbootd") == 0) {
    SerialPrint ("switching slot A and writing boot-fastboot...\r\n");
    (VOID)BootToFastbootd ();
  } else if ((AsciiStrCmp (Command, "fastboot") == 0) || (AsciiStrCmp (Command, "bootloader") == 0)) {
    SerialPrint ("writing bootonce-bootloader...\r\n");
    (VOID)BootToBootloaderFastboot ();
  } else if (AsciiStrCmp (Command, "recovery") == 0) {
    SerialPrint ("switching slot A and writing boot-recovery...\r\n");
    (VOID)BootToRecoveryA ();
  } else if ((AsciiStrCmp (Command, "edl") == 0) || (AsciiStrCmp (Command, "9008") == 0)) {
    SerialPrint ("entering EDL...\r\n");
    (VOID)BootToEdl ();
  } else if (AsciiStrCmp (Command, "diag") == 0) {
    DoCdcTest ();
  } else if (AsciiStrCmp (Command, "slot") == 0) {
    SerialPrint ("slot info\r\n");
    ShowSlotInfo ();
  } else if (Command[0] != '\0') {
    SerialPrint ("unknown command; type help\r\n");
  }
}

/**
  每个菜单 tick 调用：非阻塞读 CDC，按行分发。
**/
STATIC
VOID
SerialPoll (
  VOID
  )
{
  UINT8       Ch;
  UINTN       Size;

  // 主循环和 10 ms 定时器都会调用本函数；派发命令可能阻塞数秒，
  // 必须防止定时器在派发途中重入，把同一条命令拆成两次处理。
  if ((mSerial == NULL) || mSerialPolling) {
    return;
  }
  mSerialPolling = TRUE;

  for (;;) {
    Size = 1;
    if (EFI_ERROR (mSerial->Read (mSerial, &Size, &Ch)) || (Size == 0)) {
      break;
    }
    if ((Ch == '\r') || (Ch == '\n')) {
      if (mSerialLineLen > 0) {
        mSerialLine[mSerialLineLen] = '\0';
        SerialDispatch ((CHAR8 *)mSerialLine);
        mSerialLineLen = 0;
      }
    } else if ((Ch == 0x08) || (Ch == 0x7F)) {
      if (mSerialLineLen > 0) {
        mSerialLineLen--;
      }
    } else if ((Ch >= 0x20) && (Ch < 0x7F) && (mSerialLineLen + 1 < sizeof (mSerialLine))) {
      mSerialLine[mSerialLineLen++] = Ch;
    }
  }

  mSerialPolling = FALSE;
}

/**
  菜单隐藏时不能直接 return 让 CDC 命令失效。
  这里注册一个 10ms 周期定时事件，让 BDS 继续启动后串口仍能收命令。
**/
STATIC
VOID
EFIAPI
SerialTimerNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  SerialPoll ();
}

STATIC
VOID
StartSerialBackground (
  VOID
  )
{
  EFI_STATUS  Status;

  if (mSerial == NULL) {
    return;
  }

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  SerialTimerNotify,
                  NULL,
                  &mSerialTimer
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuMenu: CDC 后台事件创建失败 (%r)\n", Status));
    return;
  }

  Status = gBS->SetTimer (mSerialTimer, TimerPeriodic, 100000);   // 10 ms
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuMenu: CDC 后台定时器启动失败 (%r)\n", Status));
    gBS->CloseEvent (mSerialTimer);
    mSerialTimer = NULL;
  }
}

STATIC
EFI_STATUS
DoSlotSwitch (
  VOID
  )
{
  EFI_STATUS                 Status;
  UINT8                      Target;
  TB710FU_SLOT_APPLY_RESULT  Result;

  if (!mSlotOk) {
    DrawToast (L"未找到 A/B 分区表，无法切换", COLOR_DANGER);
    gBS->Stall (2000000);
    return EFI_NOT_FOUND;
  }

  // 以 boot 分区内容判定固件所在槽；检测失败时不再猜“另一槽”，避免切回自己。
  if (!GetAndroidSlot (&Target)) {
    DrawToast (L"无法判定固件槽，已中止切换", COLOR_DANGER);
    gBS->Stall (2500000);
    return EFI_NOT_FOUND;
  }

  ZeroMem (&Result, sizeof (Result));
  Status = Tb710fuSlotSetActive (Target, FALSE, &Result);
  if (EFI_ERROR (Status)) {
    DrawToast (L"切换失败，GPT 未被修改", COLOR_DANGER);
    DEBUG ((DEBUG_ERROR, "Tb710fuMenu: 切槽失败 (%r)\n", Status));
    gBS->Stall (3000000);
    return Status;
  }

  DrawToast (L"已切到安卓槽，正在重启", COLOR_OK);
  Tb710fuSlotQuery (&mSlotInfo, NULL, NULL, NULL);
  gBS->Stall (1500000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
ExecuteAction (
  IN TB710FU_MENU_ACTION  Action
  )
{
  switch (Action) {
    case ACTION_BOOT:
      return EFI_SUCCESS;
    case ACTION_PERMANENT:
      return DoSlotSwitch ();
    case ACTION_FASTBOOTD:
      return BootToFastbootd ();
    case ACTION_FASTBOOT:
      return BootToBootloaderFastboot ();
    case ACTION_RECOVERY:
      return BootToRecoveryA ();
    case ACTION_EDL:
      return BootToEdl ();
    case ACTION_ONESHOT:
      ShowSlotInfo ();
      return EFI_SUCCESS;
    case ACTION_CDC:
      DoCdcTest ();
      return EFI_SUCCESS;
    case ACTION_REBOOT:
      gRT->ResetSystem (EfiResetWarm, EFI_SUCCESS, 0, NULL);
      return EFI_SUCCESS;
    case ACTION_SHUTDOWN:
      gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
      return EFI_SUCCESS;
    default:
      return EFI_UNSUPPORTED;
  }
}

STATIC
VOID
SerialPrint (
  IN CHAR8  *Text
  )
{
  UINTN       Size;
  EFI_STATUS  Status;

  if ((mSerial == NULL) || (Text == NULL)) {
    return;
  }
  Size = AsciiStrLen (Text);
  if (Size != 0) {
    Status = mSerial->Write (mSerial, &Size, Text);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "Tb710fuMenu: CDC 写失败 (%r)\n", Status));
    }
  }
}

STATIC
VOID
DoCdcTest (
  )
{
  EFI_STATUS           Status;
  CHAR8                Buffer[4096];
  UINTN                Size;
  UINTN                Len;
  TB710FU_BATTERY_INFO Battery;
  TB710FU_PANEL_POWER_INFO Panel;

  if (mSerial == NULL) {
    DrawToast (L"未找到串口协议（CDC 未启用）", COLOR_WARN);
    gBS->Stall (2500000);
    return;
  }

  SerialPrint ("\r\n== TB710FU UEFI DIAG ==\r\n");
  if (mSlotOk) {
    Len  = AsciiSPrint (
             Buffer, sizeof (Buffer),
             "slot active=%u count=%u ab_parts=%u\r\n",
             mSlotInfo.ActiveSlot, mSlotInfo.SlotCount, mSlotInfo.AbPartitionCount
             );
  } else {
    Len  = AsciiSPrint (Buffer, sizeof (Buffer), "slot unavailable\r\n");
  }
  SerialPrint (Buffer);
  (VOID)Len;

  if (mPanelPower != NULL) {
    Size   = sizeof (Buffer);
    Status = mPanelPower->GetDiag (mPanelPower, Buffer, &Size);
    if (!EFI_ERROR (Status)) {
      SerialPrint (Buffer);
    } else {
      SerialPrint ("panel diag failed\r\n");
    }
    Size = sizeof (Panel);
    if (!EFI_ERROR (mPanelPower->GetInfo (mPanelPower, &Panel))) {
      Len = AsciiSPrint (
              Buffer, sizeof (Buffer),
              "panel: backlight=%u id=0x%02x bias=%u voutp=0x%02x voutn=0x%02x\r\n",
              Panel.BacklightPresent, Panel.BacklightId,
              Panel.BiasPresent, Panel.BiasVoutP, Panel.BiasVoutN
              );
      SerialPrint (Buffer);
    }
  } else {
    SerialPrint ("panel power protocol not found\r\n");
  }

  if (mBattery != NULL) {
    ZeroMem (&Battery, sizeof (Battery));
    if (!EFI_ERROR (mBattery->GetInfo (mBattery, &Battery))) {
      Len = AsciiSPrint (
              Buffer, sizeof (Buffer),
              "battery: %u mV %u%% estimated=%u state=%u adapter=%u\r\n",
              Battery.VoltageMv, Battery.Percent,
              Battery.Estimated, Battery.ChargeState, Battery.AdapterPresent
              );
      SerialPrint (Buffer);
      Size = sizeof (Buffer);
      if (!EFI_ERROR (mBattery->GetDiag (mBattery, Buffer, &Size))) {
        SerialPrint (Buffer);
      }
    }
  }

  SerialPrint ("== END DIAG ==\r\n");
  DrawToast (L"诊断结果已发送到串口", COLOR_OK);
  gBS->Stall (2000000);
}

//
// ------------------------- 主流程 -------------------------
//
STATIC
EFI_STATUS
InitGraphics (
  )
{
  EFI_STATUS  Status;

  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mGop);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (mGop->Mode->Info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
    mBgrOrder = FALSE;
  } else if (mGop->Mode->Info->PixelFormat == PixelRedGreenBlueReserved8BitPerColor) {
    mBgrOrder = TRUE;
  } else {
    return EFI_UNSUPPORTED;
  }

  mFb     = (UINT32 *)(UINTN)mGop->Mode->FrameBufferBase;
  mStride = mGop->Mode->Info->PixelsPerScanLine;
  mWidth  = mGop->Mode->Info->HorizontalResolution;
  mHeight = mGop->Mode->Info->VerticalResolution;

  DEBUG ((DEBUG_INFO, "Tb710fuMenu: GOP %ux%u stride %u\n", mWidth, mHeight, mStride));
  return EFI_SUCCESS;
}

STATIC
VOID
Refresh (
  IN UINT32 SecondsLeft
  )
{
  FillRect (0, 0, mWidth, mHeight, COLOR_BG);
  DrawHeader ();
  DrawLeftPanel (mSelected);
  DrawRightPanel ();
  DrawFooter (SecondsLeft);
}

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINTN       Index;
  UINT32      ElapsedMs;
  UINT32      TimeoutMs;
  BOOLEAN     TouchTap;
  UINT32      TapX;
  UINT32      TapY;
  EDGES       Now;
  BOOLEAN     PendingConfirm;
  TB710FU_MENU_ACTION PendingAction;
  BOOLEAN     YesSelected;
  CHAR16      Question[128];

  gBS->LocateProtocol (&gEfiSerialIoProtocolGuid, NULL, (VOID **)&mSerial);

  Status = InitGraphics ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuMenu: 显示不可用 (%r)，直接放行启动\n", Status));
    StartSerialBackground ();
    return EFI_SUCCESS;
  }

  gBS->LocateProtocol (&gTb710fuKeyProtocolGuid, NULL, (VOID **)&mKeys);
  gBS->LocateProtocol (&gTb710fuTouchProtocolGuid, NULL, (VOID **)&mTouch);
  gBS->LocateProtocol (&gTb710fuBatteryProtocolGuid, NULL, (VOID **)&mBattery);
  gBS->LocateProtocol (&gTb710fuPanelPowerProtocolGuid, NULL, (VOID **)&mPanelPower);

  mSlotOk = !EFI_ERROR (Tb710fuSlotQuery (&mSlotInfo, NULL, NULL, NULL));
  mSelected = 0;

  {
    TB710FU_KEY_STATE    BootKeys;
    BOOLEAN              ForceMenu;

    ZeroMem (&mMenuConfig, sizeof (mMenuConfig));
    if (!EFI_ERROR (Tb710fuMenuLoadConfig (&mMenuConfig))) {
      if (mMenuConfig.Count > 0) {
        mItems     = mMenuConfig.Items;
        mItemCount = mMenuConfig.Count;
      } else {
        // 配置只有 [boot] timeout/default 时，菜单项仍用内置项，但保留超时设置。
        Tb710fuMenuDefaultItems (mDefaultItems, &mItemCount);
        mItems = mDefaultItems;
      }
    } else {
      Tb710fuMenuDefaultItems (mDefaultItems, &mItemCount);
      mItems = mDefaultItems;
      ZeroMem (&mMenuConfig, sizeof (mMenuConfig));
    }

    ForceMenu = FALSE;
    ZeroMem (&BootKeys, sizeof (BootKeys));
    if ((mKeys != NULL) && !EFI_ERROR (mKeys->Poll (mKeys, &BootKeys))) {
      ForceMenu = BootKeys.VolumeUp || BootKeys.VolumeDown;
    }

    // 默认不显示菜单：仅按住音量键，或配置明确给出非 0 timeout 时才进入界面
    if (!ForceMenu) {
      if (!mMenuConfig.Found || !mMenuConfig.HasTimeout || (mMenuConfig.Timeout == 0)) {
        StartSerialBackground ();
        return EFI_SUCCESS;
      }
    }

    // timeout 只由配置决定；强制显示但配置没写 timeout 时一直等待，不再偷偷切安卓。
    if (mMenuConfig.HasTimeout && (mMenuConfig.Timeout > 0)) {
      TimeoutMs = (UINT32)mMenuConfig.Timeout * 1000U;
    } else {
      TimeoutMs = 0;
    }
    ElapsedMs = 0;
    mDefaultIndex  = ResolveDefaultIndex ();
    mDefaultAction = mItems[mDefaultIndex].Action;
    Refresh (TimeoutLeft (ElapsedMs, TimeoutMs));
  }

  PendingConfirm = FALSE;
  PendingAction  = ACTION_BOOT;
  YesSelected    = FALSE;

  while (TRUE) {
    PollEdges (&Now, &TouchTap, &TapX, &TapY);

    if (!PendingConfirm) {
      if (RisingEdge (Now.VolumeDown, mLastEdges.VolumeDown)) {
        mSelected = (mSelected + 1) % mItemCount;
        ElapsedMs = 0;
        Refresh (TimeoutLeft (ElapsedMs, TimeoutMs));
      }
      if (RisingEdge (Now.VolumeUp, mLastEdges.VolumeUp)) {
        mSelected = (mSelected == 0) ? mItemCount - 1 : mSelected - 1;
        ElapsedMs = 0;
        Refresh (TimeoutLeft (ElapsedMs, TimeoutMs));
      }

      if (TouchTap) {
        Index = HitTest (TapX, TapY);
        if (Index < mItemCount) {
          mSelected = Index;
          ElapsedMs = 0;
          Refresh (TimeoutLeft (ElapsedMs, TimeoutMs));
          TouchTap  = TRUE;   // 视为确认
        } else {
          TouchTap = FALSE;
        }
      }

      if (ConfirmPressed (&Now, TouchTap)) {
        ElapsedMs = 0;
        PendingAction = mItems[mSelected].Action;

        if (PendingAction == ACTION_BOOT) {
          mLastEdges = Now;
          StartSerialBackground ();
          return EFI_SUCCESS;
        }

        if ((PendingAction == ACTION_PERMANENT) ||
            (PendingAction == ACTION_SHUTDOWN))
        {
          if (PendingAction == ACTION_PERMANENT) {
            UINT8  AndroidSlot;

            if (!GetAndroidSlot (&AndroidSlot)) {
              DrawToast (L"无法判定固件槽，已中止切换", COLOR_DANGER);
              gBS->Stall (2500000);
              TimeoutMs = 0;
              Refresh (0xFFFFFFFF);
              PendingAction = ACTION_BOOT;
              mLastEdges = Now;
              continue;
            }
            UnicodeSPrint (
              Question,
              sizeof (Question),
              L"切到安卓槽 %s 并重启？安卓开机后会自动切回本固件，下次重启回到本菜单。",
              Tb710fuSlotName (AndroidSlot)
              );
          } else {
            UnicodeSPrint (Question, sizeof (Question), L"确定关机？");
          }

          PendingConfirm = TRUE;
          YesSelected    = FALSE;
          Refresh (0xFFFFFFFF);
          DrawConfirm (Question, YesSelected);
        } else {
          Status = ExecuteAction (PendingAction);
          if (EFI_ERROR (Status)) {
            TimeoutMs = 0;
          }
          Refresh (0xFFFFFFFF);
        }
      }
    } else {
      // 确认框
      if (RisingEdge (Now.VolumeUp, mLastEdges.VolumeUp) ||
          RisingEdge (Now.VolumeDown, mLastEdges.VolumeDown))
      {
        YesSelected = !YesSelected;
        Refresh (0xFFFFFFFF);
        DrawConfirm (Question, YesSelected);
      }

      if (TouchTap) {
        UINT32 BoxW = 1400;
        UINT32 BoxH = 520;
        UINT32 X    = (mWidth - BoxW) / 2;
        UINT32 Y    = (mHeight - BoxH) / 2;
        if ((TapY >= Y + 350) && (TapY <= Y + 460)) {
          if ((TapX >= X + 120) && (TapX <= X + 500)) {
            YesSelected = TRUE;
          } else if ((TapX >= X + 560) && (TapX <= X + 940)) {
            YesSelected = FALSE;
          }
          Refresh (0xFFFFFFFF);
          DrawConfirm (Question, YesSelected);
          TouchTap = TRUE;
        } else {
          TouchTap = FALSE;
        }
      }

      if (ConfirmPressed (&Now, TouchTap)) {
        PendingConfirm = FALSE;
        if (YesSelected) {
          Status = ExecuteAction (PendingAction);
          if (EFI_ERROR (Status)) {
            TimeoutMs = 0;
          }
        }
        Refresh ( 0xFFFFFFFF );
      }

    }

    mLastEdges = Now;
    SerialPoll ();
    gBS->Stall (10000);   // 10 ms
    ElapsedMs += 10;

    if (!PendingConfirm && (TimeoutMs != 0) && (ElapsedMs >= TimeoutMs)) {
      DEBUG ((DEBUG_INFO, "Tb710fuMenu: 超时无操作，执行默认项 %u\n", mDefaultIndex));
      if (mDefaultAction == ACTION_BOOT) {
        StartSerialBackground ();
        return EFI_SUCCESS;
      }

      Status = ExecuteAction (mDefaultAction);
      if (EFI_ERROR (Status)) {
        // 默认动作失败时不要退回 BDS 启动系统，停在菜单并显示错误。
        DEBUG ((DEBUG_WARN, "Tb710fuMenu: 默认动作失败 (%r)，暂停自动执行\n", Status));
        TimeoutMs = 0;
        Refresh (0xFFFFFFFF);
      } else if ((mDefaultAction != ACTION_ONESHOT) && (mDefaultAction != ACTION_CDC)) {
        return EFI_SUCCESS;   // 复位类动作正常不会返回；返回则放行 BDS
      } else {
        // 信息/诊断类动作完成后留在菜单。
        TimeoutMs = 0;
        Refresh (0xFFFFFFFF);
      }
    }

    if (!PendingConfirm) {
      if ((ElapsedMs % 1000) < 10) {
        DrawFooter (TimeoutLeft (ElapsedMs, TimeoutMs));
      }
    }
  }
}
