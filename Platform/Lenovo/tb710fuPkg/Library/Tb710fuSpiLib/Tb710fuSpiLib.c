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
#define SE_GENI_STATUS                0x0040U
#define GENI_SER_M_CLK_CFG            0x0048U
#define SE_GENI_CLK_SEL               0x007CU
#define SE_GENI_CFG_SEQ_START         0x0084U
#define SE_GENI_DMA_MODE_EN           0x0258U
#define SE_GENI_M_CMD0                0x0600U
#define SE_GENI_M_CMD_CTRL_REG        0x0604U
#define SE_GENI_M_IRQ_STATUS          0x0610U
#define SE_GENI_M_IRQ_EN              0x0614U
#define SE_GENI_M_IRQ_CLEAR           0x0618U
#define SE_GENI_TX_FIFO0              0x0700U
#define SE_GENI_RX_FIFO0              0x0780U
#define SE_GENI_TX_FIFO_STATUS        0x0800U
#define SE_GENI_RX_FIFO_STATUS        0x0804U
#define SE_GENI_M_GP_LENGTH          0x0910U
#define SE_HW_PARAM_0                 0x0E24U
#define SE_HW_PARAM_1                 0x0E28U

//
// SPI 专用寄存器（spi-geni-qcom.c）
//
#define SE_SPI_CPHA                   0x0224U
#define SE_SPI_CPOL                   0x0230U
#define SE_SPI_TRANS_CFG              0x025CU
#define SE_SPI_WORD_LEN               0x0268U
#define SE_SPI_TX_TRANS_LEN           0x026CU
#define SE_SPI_RX_TRANS_LEN           0x0270U

//
// 位域
//
#define GENI_IO_MUX_0_EN              BIT0
#define START_TRIGGER                 BIT0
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

//
// SPI M_CMD 操作码
//
#define SPI_TX_ONLY                   1U
#define SPI_RX_ONLY                   2U
#define SPI_TX_RX                     7U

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
  UINT32  Words;
  UINT32  Fifo;
  UINTN   Byte;

  FifoStatus = MmioRead32 (Base + SE_GENI_RX_FIFO_STATUS);
  Words      = FifoStatus & 0x01FFFFFFU;

  while (Words > 0) {
    Fifo = MmioRead32 (Base + SE_GENI_RX_FIFO0);
    for (Byte = 0; Byte < FIFO_BYTES_PER_WORD; Byte++) {
      if ((RxBuffer != NULL) && (*RxIndex < RxLength)) {
        RxBuffer[*RxIndex] = (UINT8)(Fifo >> (Byte * 8));
        (*RxIndex)++;
      }
    }
    Words--;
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

  Rev = MmioRead32 (Base + 0x68);  // GENI_FW_REVISION_RO
  if ((Rev == 0) || (Rev == 0xFFFFFFFFU)) {
    DEBUG ((DEBUG_WARN, "Tb710fuSpi: GENI 版本寄存器不可读（0x%x），触控将禁用\n", Rev));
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

  // 关闭 DMA，走 FIFO
  MmioWrite32 (Base + SE_GENI_DMA_MODE_EN, 0);

  // 字长 8 位（寄存器值 = bits - 4）
  MmioWrite32 (Base + SE_SPI_WORD_LEN, (8 - 4) & 0x3FF);

  // 模式 0：CPHA=0、CPOL=0；硬件 CS 切换
  MmioWrite32 (Base + SE_SPI_CPHA, 0);
  MmioWrite32 (Base + SE_SPI_CPOL, 0);
  MmioWrite32 (Base + SE_SPI_TRANS_CFG, CS_TOGGLE);

  // 使能全部 IO 输出（含 CS）
  MmioWrite32 (Base + GENI_OUTPUT_CTRL, GENI_IO_MUX_0_EN);

  // 时钟分频：SE 输入时钟按 100MHz 估算，得到接近目标频率的分频值
  Div = 100000000U / (FrequencyHz == 0 ? 9600000U : FrequencyHz);
  if (Div < 1) {
    Div = 1;
  }
  if (Div > 0xFF) {
    Div = 0xFF;
  }
  MmioWrite32 (Base + GENI_SER_M_CLK_CFG, Div << CLK_DIV_SHFT);
  MmioWrite32 (Base + SE_GENI_CLK_SEL, 0);

  // 启动配置序列
  MmioWrite32 (Base + SE_GENI_CFG_SEQ_START, START_TRIGGER);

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

  // 清残留状态
  MmioWrite32 (Base + SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFFU);

  // 传输长度
  MmioWrite32 (Base + SE_SPI_TX_TRANS_LEN, (UINT32)TxLength & 0xFFFFFF);
  MmioWrite32 (Base + SE_SPI_RX_TRANS_LEN, (UINT32)RxLength & 0xFFFFFF);

  // 先填 TX FIFO，避免命令启动后 FIFO 空导致 underrun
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

  // 发起命令
  MmioWrite32 (Base + SE_GENI_M_CMD0, (Opcode << M_OPCODE_SHFT));

  RxIndex = 0;
  Status  = WaitCommandDone (Base, RxBuffer, RxLength, &RxIndex);
  if (EFI_ERROR (Status)) {
    // 尝试取消并复位通道
    MmioWrite32 (Base + SE_GENI_M_CMD_CTRL_REG, BIT1 | BIT2);
    return Status;
  }

  return EFI_SUCCESS;
}
