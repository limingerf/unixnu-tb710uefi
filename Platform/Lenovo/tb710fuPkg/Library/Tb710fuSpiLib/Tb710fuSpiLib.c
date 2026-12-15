/** @file
  TB710FU QUPv3 GENI SPI 主控实现。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>

#include "Library/Tb710fuSpiLib.h"

//
// GENI 通用寄存器（geni-se.h）
//
#define GENI_FORCE_DEFAULT_REG        0x0020U
#define GENI_OUTPUT_CTRL              0x0024U
#define GENI_CGC_CTRL                 0x0028U
#define SE_GENI_STATUS                0x0040U
#define GENI_SER_M_CLK_CFG            0x0048U
#define SE_GENI_CLK_SEL               0x007CU
#define SE_GENI_BYTE_GRAN             0x0254U
#define SE_GENI_DMA_MODE_EN           0x0258U
#define SE_GENI_TX_PACKING_CFG0       0x0260U
#define SE_GENI_TX_PACKING_CFG1       0x0264U
#define SE_GENI_RX_PACKING_CFG0       0x0284U
#define SE_GENI_RX_PACKING_CFG1       0x0288U
#define SE_GENI_M_CMD0                0x0600U
#define SE_GENI_M_CMD_CTRL_REG        0x0604U
#define SE_GENI_M_IRQ_STATUS          0x0610U
#define SE_GENI_M_IRQ_EN              0x0614U
#define SE_GENI_M_IRQ_CLEAR           0x0618U
#define SE_GENI_S_IRQ_EN              0x0644U
#define SE_GENI_S_IRQ_CLEAR           0x0648U
#define SE_GENI_TX_FIFO0              0x0700U
#define SE_GENI_RX_FIFO0              0x0780U
#define SE_GENI_TX_FIFO_STATUS        0x0800U
#define SE_GENI_RX_FIFO_STATUS        0x0804U
#define SE_GENI_TX_WATERMARK          0x080CU
#define SE_GENI_RX_WATERMARK          0x0810U
#define SE_GENI_RX_RFR_WATERMARK      0x0814U
#define SE_GENI_GSI_EVENT_EN          0x0E18U
#define SE_GENI_IRQ_EN                0x0E1CU
#define SE_HW_PARAM_0                 0x0E24U
#define SE_HW_PARAM_1                 0x0E28U
#define SE_GENI_DMA_GENERAL_CFG       0x0E30U

//
// SPI 专用寄存器（spi-geni-qcom.c）
//
#define SE_SPI_CPHA                   0x0224U
#define SE_SPI_LOOPBACK               0x022CU
#define SE_SPI_CPOL                   0x0230U
#define SE_SPI_DEMUX_OUTPUT_INV       0x024CU
#define SE_SPI_DEMUX_SEL              0x0250U
#define SE_SPI_TRANS_CFG              0x025CU
#define SE_SPI_WORD_LEN               0x0268U
#define SE_SPI_TX_TRANS_LEN           0x026CU
#define SE_SPI_RX_TRANS_LEN           0x0270U

//
// 位域
//
#define GENI_DEFAULT_OUTPUT_CTRL      0x7FU
#define GENI_DEFAULT_CGC              0x7FU
#define GENI_SER_CLK_EN               BIT0
#define CS_TOGGLE                     BIT1
#define M_GENI_CMD_ACTIVE             BIT0
#define GENI_DMA_MODE_EN              BIT0
#define M_OPCODE_SHFT                 27U
#define CLK_DIV_SHFT                  4U

#define M_CMD_DONE                    BIT0
#define M_CMD_OVERRUN                 BIT1
#define M_ILLEGAL_CMD                 BIT2
#define M_CMD_FAILURE                 BIT3
#define M_CMD_CANCEL                  BIT4
#define M_CMD_ABORT                   BIT5
#define M_RX_FIFO_RD_ERR              BIT24
#define M_RX_FIFO_WR_ERR              BIT25
#define M_RX_FIFO_WATERMARK           BIT26
#define M_RX_FIFO_LAST                BIT27
#define M_TX_FIFO_RD_ERR              BIT28
#define M_TX_FIFO_WR_ERR              BIT29
#define M_TX_FIFO_WATERMARK           BIT30

//
// SPI M_CMD 操作码（与 Tb710fuGeni.h 一致：TX_ONLY=1, RX_ONLY=2, TX_RX=3）
//
#define SPI_TX_ONLY                   1U
#define SPI_RX_ONLY                   2U
#define SPI_TX_RX                     3U

//
// 8-bit 4x8 MSB-first 打包配置（来自 Tb710fuGeni.c geni_config_packing）
//
#define GENI_PACK_8B_4W_CFG0          0x0007F8FEU
#define GENI_PACK_8B_4W_CFG1          0x000FFEFEU

//
// FIFO 参数（SE_HW_PARAM_0 = TX，SE_HW_PARAM_1 = RX）
//
// 寄存器里的 depth 是 FIFO 元素个数，width 是每个元素的位宽。
// 8 位 SPI 默认按 4x8 打包，因此一个 32 位 FIFO 元素容纳 4 字节。
//
#define FIFO_DEPTH_SHFT               16U
#define FIFO_DEPTH_MASK               0xFFU
#define FIFO_BYTES_PER_WORD           4U

#define MAX_FIFO_BYTES                256U
#define POLL_LIMIT                    200000U

typedef struct {
  UINTN    Base;
  UINTN    TxDepth;
  UINTN    RxDepth;
  BOOLEAN  Ready;
} TB710FU_SPI_STATE;

STATIC TB710FU_SPI_STATE  mSpi = { 0, 0, 0, FALSE };

/**
  把 RX FIFO 里已到达的数据搬到 RxBuffer。

  GENI 在 FIFO 模式下不会自动把接收数据写进内存，必须在命令执行期间
  持续排空 FIFO；否则总长度超过 FIFO 深度时后面的字节会溢出丢失。
**/
STATIC
VOID
DrainRxFifo (
  IN     UINTN  Base,
  IN     UINT8  *RxBuffer OPTIONAL,
  IN     UINTN  RxLength,
  IN OUT UINTN  *RxIndex
  )
{
  UINT32  FifoStatus;
  UINTN   Bytes;
  UINTN   Read;
  UINT32  Fifo;
  UINTN   InWord;
  UINTN   Byte;

  FifoStatus = MmioRead32 (Base + SE_GENI_RX_FIFO_STATUS);
  Bytes      = (UINTN)(FifoStatus & 0x01FFFFFFU) * FIFO_BYTES_PER_WORD;
  if ((Bytes != 0) && ((FifoStatus & BIT31) != 0)) {
    UINTN  Valid = (UINTN)((FifoStatus >> 28) & 0x7U);
    if ((Valid != 0) && (Valid < FIFO_BYTES_PER_WORD)) {
      Bytes -= (FIFO_BYTES_PER_WORD - Valid);
    }
  }

  Read = 0;
  while (Read < Bytes) {
    Fifo   = MmioRead32 (Base + SE_GENI_RX_FIFO0);
    InWord = Bytes - Read;
    if (InWord > FIFO_BYTES_PER_WORD) {
      InWord = FIFO_BYTES_PER_WORD;
    }
    for (Byte = 0; Byte < InWord; Byte++) {
      if ((RxBuffer != NULL) && (*RxIndex < RxLength)) {
        RxBuffer[*RxIndex] = (UINT8)(Fifo >> (Byte * 8));
        (*RxIndex)++;
      }
    }
    Read += InWord;
  }
}

/**
  读 GENI 状态寄存器判断命令是否结束，同时排空 RX FIFO。
**/
STATIC
EFI_STATUS
WaitCommandDone (
  IN     UINTN  Base,
  IN     UINT8  *RxBuffer OPTIONAL,
  IN     UINTN  RxLength,
  IN OUT UINTN  *RxIndex
  )
{
  UINTN   Poll;
  UINT32  Irq;

  for (Poll = 0; Poll < POLL_LIMIT; Poll++) {
    DrainRxFifo (Base, RxBuffer, RxLength, RxIndex);
    Irq = MmioRead32 (Base + SE_GENI_M_IRQ_STATUS);
    if ((Irq & (M_CMD_DONE | M_CMD_FAILURE | M_ILLEGAL_CMD | M_CMD_ABORT | M_RX_FIFO_RD_ERR | M_RX_FIFO_WR_ERR)) != 0) {
      // 清状态
      MmioWrite32 (Base + SE_GENI_M_IRQ_CLEAR, Irq);
      if ((Irq & (M_CMD_FAILURE | M_ILLEGAL_CMD | M_CMD_ABORT | M_RX_FIFO_RD_ERR | M_RX_FIFO_WR_ERR)) != 0) {
        DEBUG ((DEBUG_WARN, "Tb710fuSpi: 命令失败，IRQ 状态 0x%x\n", Irq));
        return EFI_DEVICE_ERROR;
      }
      DrainRxFifo (Base, RxBuffer, RxLength, RxIndex);
      return EFI_SUCCESS;
    }
    MicroSecondDelay (1);
  }

  return EFI_TIMEOUT;
}

EFI_STATUS
EFIAPI
Tb710fuSpiInitialize (
  IN UINTN  Base,
  IN UINT32 FrequencyHz
  )
{
  UINT32  Rev;
  UINT32  HwParam0;
  UINT32  HwParam1;
  UINT32  TxWords;
  UINT32  RxWords;
  UINT32  Div;

  if (Base == 0) {
    return EFI_INVALID_PARAMETER;
  }

  // 先对 GCC QUP1 WRAP1 + SE4 时钟投票并严格检查全部 4 个 wrap CBCR + SE4 CBCR（与 Tb710fuInputProbe.cpp 一致）
  if (Base == 0x00A90000U) {
    CONST UINT32  Wanted     = (0xFU << 18) | (1U << 26);
    CONST UINTN   WrapRegs[4] = { 0x00123154U, 0x00123144U, 0x0012313CU, 0x00123140U };
    UINT32        Vote;
    UINT32        Held;
    UINTN         Wait;
    UINTN         Idx;
    BOOLEAN       Running;

    Vote = MmioRead32 (0x00152008U);
    if (Vote == 0xFFFFFFFFU) {
      DEBUG ((DEBUG_WARN, "Tb710fuSpi: GCC QUP1 投票寄存器不可用，跳过触控初始化\n"));
      return EFI_NOT_READY;
    }
    MmioWrite32 (0x00152008U, Vote | Wanted);
    MemoryFence ();
    Held = MmioRead32 (0x00152008U);
    if ((Held == 0xFFFFFFFFU) || ((Held & Wanted) != Wanted)) {
      DEBUG ((DEBUG_WARN, "Tb710fuSpi: GCC QUP1 投票未生效 (0x%x)，跳过触控初始化\n", Held));
      return EFI_NOT_READY;
    }

    Running = FALSE;
    for (Wait = 0; Wait < 50; Wait++) {
      Running = TRUE;
      for (Idx = 0; Idx < 4; Idx++) {
        UINT32   Cb        = MmioRead32 (WrapRegs[Idx]);
        BOOLEAN  AhbHwGate = ((Idx == 2) || (Idx == 3)) && ((Cb & 2U) != 0);
        if ((Cb == 0xFFFFFFFFU) || (((Cb & BIT31) != 0) && !AhbHwGate)) {
          Running = FALSE;
        }
      }
      {
        UINT32  SeCb = MmioRead32 (0x001183BCU);
        if ((SeCb == 0xFFFFFFFFU) || ((SeCb & BIT31) != 0)) {
          Running = FALSE;
        }
      }
      if (Running) {
        break;
      }
      MicroSecondDelay (1000);
    }
    if (!Running) {
      DEBUG ((DEBUG_WARN, "Tb710fuSpi: GCC QUP1 WRAP1/SE4 时钟未就绪 (SE4=0x%x)，跳过触控初始化\n", MmioRead32 (0x001183BCU)));
      return EFI_NOT_READY;
    }
  }

  Rev = MmioRead32 (Base + 0x68);  // GENI_FW_REVISION_RO
  if ((Rev == 0) || (Rev == 0xFFFFFFFFU) || (((Rev >> 8) & 0xFFU) != 1U)) {
    DEBUG ((DEBUG_WARN, "Tb710fuSpi: GENI 版本寄存器不可用（0x%x），触控将禁用\n", Rev));
    return EFI_NOT_READY;
  }

  HwParam0 = MmioRead32 (Base + SE_HW_PARAM_0);
  HwParam1 = MmioRead32 (Base + SE_HW_PARAM_1);
  TxWords  = (HwParam0 >> FIFO_DEPTH_SHFT) & FIFO_DEPTH_MASK;
  RxWords  = (HwParam1 >> FIFO_DEPTH_SHFT) & FIFO_DEPTH_MASK;

  if ((TxWords == 0) || (TxWords > 64)) {
    TxWords = 16;
  }
  if ((RxWords == 0) || (RxWords > 64)) {
    RxWords = 16;
  }

  mSpi.Base    = Base;
  mSpi.TxDepth = (UINTN)TxWords * FIFO_BYTES_PER_WORD;
  mSpi.RxDepth = (UINTN)RxWords * FIFO_BYTES_PER_WORD;

  if (mSpi.TxDepth > MAX_FIFO_BYTES) {
    mSpi.TxDepth = MAX_FIFO_BYTES;
  }
  if (mSpi.RxDepth > MAX_FIFO_BYTES) {
    mSpi.RxDepth = MAX_FIFO_BYTES;
  }

  // 与实机验证的 Tb710fuGeni.c 保持一致：保留固件状态，清中断并配置 FIFO/Packing/SPI Mode 0
  MmioWrite32 (Base + SE_GENI_IRQ_EN, 0);
  MmioWrite32 (Base + SE_GENI_GSI_EVENT_EN, 0);
  MmioWrite32 (Base + SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFFU);
  MmioWrite32 (Base + SE_GENI_S_IRQ_CLEAR, 0xFFFFFFFFU);
  MmioWrite32 (Base + GENI_CGC_CTRL, MmioRead32 (Base + GENI_CGC_CTRL) | GENI_DEFAULT_CGC);
  MmioWrite32 (Base + SE_GENI_DMA_GENERAL_CFG, MmioRead32 (Base + SE_GENI_DMA_GENERAL_CFG) | 0x0FU);
  MmioWrite32 (Base + GENI_OUTPUT_CTRL, GENI_DEFAULT_OUTPUT_CTRL);
  MmioWrite32 (Base + SE_GENI_DMA_MODE_EN, MmioRead32 (Base + SE_GENI_DMA_MODE_EN) & ~GENI_DMA_MODE_EN);
  MmioWrite32 (Base + SE_GENI_RX_WATERMARK, (TxWords > 3) ? (TxWords - 3) : 1);
  MmioWrite32 (Base + SE_GENI_RX_RFR_WATERMARK, (TxWords > 2) ? (TxWords - 2) : 1);
  MmioWrite32 (
    Base + SE_GENI_M_IRQ_EN,
    M_CMD_DONE | M_RX_FIFO_RD_ERR | M_RX_FIFO_WR_ERR |
    M_TX_FIFO_RD_ERR | M_TX_FIFO_WR_ERR |
    M_TX_FIFO_WATERMARK | M_RX_FIFO_WATERMARK | M_RX_FIFO_LAST
    );

  // 模式 0：CPHA=0、CPOL=0、CS0、关闭 CS_TOGGLE
  MmioWrite32 (Base + SE_SPI_LOOPBACK, 0);
  MmioWrite32 (Base + SE_SPI_DEMUX_SEL, 0);
  MmioWrite32 (Base + SE_SPI_CPHA, 0);
  MmioWrite32 (Base + SE_SPI_CPOL, 0);
  MmioWrite32 (Base + SE_SPI_DEMUX_OUTPUT_INV, 0);
  MmioWrite32 (Base + SE_SPI_TRANS_CFG, MmioRead32 (Base + SE_SPI_TRANS_CFG) & ~CS_TOGGLE);

  // 8-bit 4x8 MSB-first 打包 + 字长 8 位（寄存器值 = bits - 4）
  MmioWrite32 (Base + SE_GENI_TX_PACKING_CFG0, GENI_PACK_8B_4W_CFG0);
  MmioWrite32 (Base + SE_GENI_TX_PACKING_CFG1, GENI_PACK_8B_4W_CFG1);
  MmioWrite32 (Base + SE_GENI_RX_PACKING_CFG0, GENI_PACK_8B_4W_CFG0);
  MmioWrite32 (Base + SE_GENI_RX_PACKING_CFG1, GENI_PACK_8B_4W_CFG1);
  MmioWrite32 (Base + SE_GENI_BYTE_GRAN, 0);
  MmioWrite32 (Base + SE_SPI_WORD_LEN, (8 - 4) & 0x3FF);

  // SE 根时钟为 19.2MHz TCXO，9.6MHz 对应 div=2，且必须置位 GENI_SER_CLK_EN (BIT0)
  Div = (19200000U + (FrequencyHz == 0 ? 9600000U : FrequencyHz) - 1U) /
        (FrequencyHz == 0 ? 9600000U : FrequencyHz);
  if (Div < 1) {
    Div = 1;
  }
  if (Div > 0xFFF) {
    Div = 0xFFF;
  }
  MmioWrite32 (Base + SE_GENI_CLK_SEL, 0);
  MmioWrite32 (Base + GENI_SER_M_CLK_CFG, (Div << CLK_DIV_SHFT) | GENI_SER_CLK_EN);
  MemoryFence ();

  mSpi.Ready = TRUE;
  DEBUG ((
    DEBUG_INFO,
    "Tb710fuSpi: SE 0x%lx 就绪，版本 0x%x，FIFO tx=%u rx=%u，分频 %u\n",
    (UINT64)Base,
    Rev,
    mSpi.TxDepth,
    mSpi.RxDepth,
    Div
    ));

  return EFI_SUCCESS;
}

VOID
EFIAPI
Tb710fuSpiSetMode (
  IN UINTN    Base,
  IN BOOLEAN  Cpol,
  IN BOOLEAN  Cpha
  )
{
  if (!mSpi.Ready || (Base != mSpi.Base)) {
    return;
  }
  MmioWrite32 (Base + SE_SPI_CPOL, Cpol ? 1U : 0U);
  MmioWrite32 (Base + SE_SPI_CPHA, Cpha ? 1U : 0U);
  MemoryFence ();
}

BOOLEAN
EFIAPI
Tb710fuSpiIsReady (
  IN UINTN Base
  )
{
  return (mSpi.Ready && (mSpi.Base == Base));
}

EFI_STATUS
EFIAPI
Tb710fuSpiTransfer (
  IN  UINTN       Base,
  IN  CONST UINT8 *TxBuffer OPTIONAL,
  IN  UINTN       TxLength,
  OUT UINT8       *RxBuffer OPTIONAL,
  IN  UINTN       RxLength
  )
{
  EFI_STATUS  Status;
  UINT32      Opcode;
  UINTN       Index;
  UINTN       RxIndex;
  UINT32      Fifo;

  if (!mSpi.Ready || (Base != mSpi.Base)) {
    return EFI_NOT_READY;
  }

  // TX 必须在启动命令前全部压入 FIFO，所以受 FIFO 深度限制；
  // RX 在等待命令完成的过程中持续排空，不再受 FIFO 深度限制。
  if ((TxLength > mSpi.TxDepth) || (RxLength > 0x10000U)) {
    return EFI_BAD_BUFFER_SIZE;
  }
  if ((TxLength > 0) && (TxBuffer == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((TxLength == 0) && (RxLength == 0)) {
    return EFI_SUCCESS;
  }

  if (TxLength == 0) {
    Opcode = SPI_RX_ONLY;
  } else if (RxLength == 0) {
    Opcode = SPI_TX_ONLY;
  } else {
    Opcode = SPI_TX_RX;
  }

  // 传输长度
  if (TxLength > 0) {
    MmioWrite32 (Base + SE_SPI_TX_TRANS_LEN, (UINT32)TxLength & 0xFFFFFF);
  }
  if (RxLength > 0) {
    MmioWrite32 (Base + SE_SPI_RX_TRANS_LEN, (UINT32)RxLength & 0xFFFFFF);
  }

  // 清残留状态后先发起命令，再压入 TX FIFO（与实机验证的 Tb710fuGeni.c 顺序一致）
  MmioWrite32 (Base + SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFFU);
  MmioWrite32 (Base + SE_GENI_M_CMD0, (Opcode << M_OPCODE_SHFT));

  if ((TxBuffer != NULL) && (TxLength > 0)) {
    for (Index = 0; Index < TxLength; Index++) {
      if ((Index % 4) == 0) {
        Fifo = 0;
      }
      Fifo |= (UINT32)TxBuffer[Index] << ((Index % 4) * 8);
      if (((Index % 4) == 3) || (Index + 1 == TxLength)) {
        MmioWrite32 (Base + SE_GENI_TX_FIFO0, Fifo);
      }
    }
  }

  RxIndex = 0;
  Status  = WaitCommandDone (Base, RxBuffer, RxLength, &RxIndex);
  if (EFI_ERROR (Status)) {
    // 尝试取消并复位通道
    MmioWrite32 (Base + SE_GENI_M_CMD_CTRL_REG, BIT1 | BIT2);
    return Status;
  }

  return EFI_SUCCESS;
}
