/** @file
  TB710FU 面板（Novatek NT36532 WQHD，双 DSI + DSC）初始化资料。

  数据来源：SpendyYT/tb710fu-linux 的
  drivers/gpu/drm/panel/panel-nt36532-wqhd-dual-dsi-dsc.c（GPL-2.0-only）。
  本文件只做「事实搬运 + 结构化」，**当前固件未调用**：显示仍复用 ABL 点亮结果。
  详见 Resources/Panel/nt36532-init-sequence.md。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_PANEL_H_
#define TB710FU_PANEL_H_

#include <Uefi.h>

//
// 时序（120 Hz，单位：像素 / 行）
//
#define TB710FU_DSI_HDISPLAY      3200U
#define TB710FU_DSI_HSYNC_START   (3200U + 276U)                 // 3476
#define TB710FU_DSI_HSYNC_END     (3200U + 276U + 16U)           // 3492
#define TB710FU_DSI_HTOTAL        (3200U + 276U + 16U + 32U)     // 3524
#define TB710FU_DSI_VDISPLAY      2000U
#define TB710FU_DSI_VSYNC_START   (2000U + 26U)                  // 2026
#define TB710FU_DSI_VSYNC_END     (2000U + 26U + 2U)             // 2028
#define TB710FU_DSI_VTOTAL        (2000U + 26U + 2U + 232U)      // 2260

#define TB710FU_DSI_LANES         4U
#define TB710FU_DSI_REFRESH_HZ    120U
#define TB710FU_DSI_RESET_GPIO    133U

//
// DSC v1.1：800x20 slice，2 slice，8bpc，8bpp（打包值 8 << 4）
//
#define TB710FU_DSC_VERSION_MAJOR  1U
#define TB710FU_DSC_VERSION_MINOR  1U
#define TB710FU_DSC_SLICE_WIDTH    800U
#define TB710FU_DSC_SLICE_HEIGHT   20U
#define TB710FU_DSC_SLICE_COUNT    2U
#define TB710FU_DSC_BPC            8U
#define TB710FU_DSC_BPP_PACKED     (8U << 4)
#define TB710FU_DSC_BLOCK_PRED     1U

//
// 一条 DSI DCS 写命令：命令字 + 最多 15 字节参数
//
typedef struct {
  UINT8    Command;
  UINT8    DataLength;
  UINT8    Data[15];
} TB710FU_DSI_INIT_COMMAND;

//
// 初始化序列（按顺序发送）。PPS（DCS 0x9A）不在此表内：
// 它需要按 DSC 参数在运行时打包 128 字节。
//
STATIC CONST TB710FU_DSI_INIT_COMMAND  mTb710fuPanelInit[] = {
  { 0xFF, 1, { 0x2A } },
  { 0xFB, 1, { 0x01 } },
  { 0xBC, 2, { 0x66, 0x06 } },

  { 0xFF, 1, { 0xF0 } },
  { 0xFB, 1, { 0x01 } },
  { 0xFA, 1, { 0x05 } },
  { 0x76, 1, { 0x16 } },

  { 0xFF, 1, { 0x27 } },
  { 0xFB, 1, { 0x01 } },
  { 0xD0, 1, { 0x13 } },
  { 0xD1, 1, { 0x54 } },
  { 0xD2, 1, { 0x38 } },
  { 0xDE, 1, { 0x40 } },
  { 0xDF, 1, { 0x02 } },

  { 0xFF, 1, { 0x23 } },
  { 0xFB, 1, { 0x01 } },
  { 0x00, 1, { 0x80 } },
  { 0x05, 1, { 0x24 } },
  { 0x07, 1, { 0x00 } },
  { 0x08, 1, { 0x01 } },
  { 0x09, 1, { 0xC2 } },
  { 0x10, 1, { 0x00 } },
  { 0x11, 1, { 0x03 } },
  { 0x12, 1, { 0xEB } },
  { 0x15, 1, { 0x15 } },
  { 0x16, 1, { 0x13 } },

  { 0x30, 1, { 0xFF } },
  { 0x31, 1, { 0xFF } },
  { 0x32, 1, { 0xFF } },
  { 0x33, 1, { 0xFC } },
  { 0x34, 1, { 0xF9 } },
  { 0x35, 1, { 0xF5 } },
  { 0x36, 1, { 0xF2 } },
  { 0x37, 1, { 0xF0 } },
  { 0x38, 1, { 0xED } },
  { 0x39, 1, { 0xEB } },
  { 0x3A, 1, { 0xE8 } },
  { 0x3B, 1, { 0xE5 } },
  { 0x3D, 1, { 0xE3 } },
  { 0x3F, 1, { 0xE0 } },
  { 0x40, 1, { 0xDE } },
  { 0x41, 1, { 0xDB } },
  { 0x58, 1, { 0xFF } },
  { 0x59, 1, { 0xFF } },
  { 0x5A, 1, { 0xFA } },
  { 0x5B, 1, { 0xF7 } },
  { 0x5C, 1, { 0xF2 } },
  { 0x5D, 1, { 0xEB } },
  { 0x5E, 1, { 0xE3 } },
  { 0x5F, 1, { 0xD9 } },
  { 0x60, 1, { 0xD1 } },
  { 0x61, 1, { 0xCC } },
  { 0x62, 1, { 0xC7 } },
  { 0x63, 1, { 0xBF } },
  { 0x64, 1, { 0xBA } },
  { 0x65, 1, { 0xB5 } },
  { 0x66, 1, { 0xB0 } },
  { 0x67, 1, { 0xAB } },

  { 0x19, 1, { 0x00 } },
  { 0x1A, 1, { 0x02 } },
  { 0x1B, 1, { 0x04 } },
  { 0x1C, 1, { 0x08 } },
  { 0x1D, 1, { 0x0E } },
  { 0x1E, 1, { 0x14 } },
  { 0x1F, 1, { 0x18 } },
  { 0x20, 1, { 0x1E } },
  { 0x21, 1, { 0x22 } },
  { 0x22, 1, { 0x26 } },
  { 0x23, 1, { 0x2A } },
  { 0x24, 1, { 0x30 } },
  { 0x25, 1, { 0x34 } },
  { 0x26, 1, { 0x38 } },
  { 0x27, 1, { 0x3C } },
  { 0x28, 1, { 0x3F } },
  { 0x29, 1, { 0x10 } },
  { 0x2B, 1, { 0x28 } },

  { 0xFF, 1, { 0x25 } },
  { 0xFB, 1, { 0x01 } },
  { 0xC0, 1, { 0x0C } },

  { 0xFF, 1, { 0x24 } },
  { 0xFB, 1, { 0x01 } },
  { 0x98, 1, { 0x80 } },

  { 0xFF, 1, { 0x10 } },
  { 0xFB, 1, { 0x01 } },
  { 0x51, 1, { 0xFF } },   // 亮度初值
  { 0x53, 1, { 0x24 } },
  { 0x55, 1, { 0x01 } },
  { 0x3B, 6, { 0x03, 0xEA, 0x1A, 0x04, 0x04, 0x00 } },

  { 0x90, 1, { 0x03 } },   // DSC enable（之后发 PPS 0x9A）
  { 0x9D, 1, { 0x01 } },
  { 0xB2, 1, { 0x91 } },
  { 0xB3, 1, { 0x40 } },

  { 0x05, 0, { 0 } },      // exit sleep（随后 120 ms）
  { 0x29, 0, { 0 } },      // display on（随后 20 ms）
};

#endif
