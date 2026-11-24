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
// FIFO 参数（SE_HW_PARAM_1）
//
#define TX_FIFO_WIDTH_SHFT            24U
#define TX_FIFO_DEPTH_SHFT            16U
#define RX_FIFO_WIDTH_SHFT            24U
#define RX_FIFO_DEPTH_SHFT            16U

#define MAX_FIFO_BYTES                64U
#define POLL_LIMIT                    200000U

typedef struct {
  UINTN    Base;
  UINTN    TxDepth;
  UINTN    RxDepth;
  BOOLEAN  Ready;
} TB710FU_SPI_STATE;

STATIC TB710FU_SPI_STATE  mSpi = { 0, 0, 0, FALSE };

/**
  读 GENI 状态寄存器判断命令是否结束。
**/
STATIC
EFI_STATUS
WaitCommandDone (
  IN UINTN Base
  )
{
  UINTN   Poll;
  UINT32  Irq;

  for (Poll = 0; Poll < POLL_LIMIT; Poll++) {
    Irq = MmioRead32 (Base + SE_GENI_M_IRQ_STATUS);
    if ((Irq & (M_CMD_DONE | M_CMD_FAILURE | M_ILLEGAL_CMD | M_CMD_ABORT | M_RX_FIFO_RD_ERR | M_RX_FIFO_WR_ERR)) != 0) {
      // 清状态
      MmioWrite32 (Base + SE_GENI_M_IRQ_CLEAR, Irq);
      if ((Irq & (M_CMD_FAILURE | M_ILLEGAL_CMD | M_CMD_ABORT | M_RX_FIFO_RD_ERR | M_RX_FIFO_WR_ERR)) != 0) {
        DEBUG ((DEBUG_WARN, "Tb710fuSpi: 命令失败，IRQ 状态 0x%x\n", Irq));
        return EFI_DEVICE_ERROR;
      }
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
  UINT32  HwParam1;
  UINT32  TxDepth;
  UINT32  RxDepth;
  UINT32  Div;

  if (Base == 0) {
    return EFI_INVALID_PARAMETER;
  }

  Rev = MmioRead32 (Base + 0x68);  // GENI_FW_REVISION_RO
  if ((Rev == 0) || (Rev == 0xFFFFFFFFU)) {
    DEBUG ((DEBUG_WARN, "Tb710fuSpi: GENI 版本寄存器不可读（0x%x），触控将禁用\n", Rev));
    return EFI_NOT_READY;
  }

  HwParam1 = MmioRead32 (Base + SE_HW_PARAM_1);
  TxDepth  = (HwParam1 >> TX_FIFO_DEPTH_SHFT) & 0x1F;
  RxDepth  = (HwParam1 >> RX_FIFO_DEPTH_SHFT) & 0x1F;

  if ((TxDepth == 0) || (TxDepth > 8) || (RxDepth == 0) || (RxDepth > 8)) {
    // 归一化到保守值，避免越界写 FIFO
    TxDepth = 2;
    RxDepth = 2;
  }

  mSpi.Base    = Base;
  mSpi.TxDepth = (UINTN)1 << TxDepth;
  mSpi.RxDepth = (UINTN)1 << RxDepth;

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
  UINT32      Fifo;

  if (!mSpi.Ready || (Base != mSpi.Base)) {
    return EFI_NOT_READY;
  }

  if ((TxLength > mSpi.TxDepth) || (RxLength > mSpi.RxDepth)) {
    return EFI_BAD_BUFFER_SIZE;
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

  Status = WaitCommandDone (Base);
  if (EFI_ERROR (Status)) {
    // 尝试取消并复位通道
    MmioWrite32 (Base + SE_GENI_M_CMD_CTRL_REG, BIT1 | BIT2);
    return Status;
  }

  // 读回 RX FIFO
  if ((RxBuffer != NULL) && (RxLength > 0)) {
    for (Index = 0; Index < RxLength; Index++) {
      if ((Index % 4) == 0) {
        Fifo = MmioRead32 (Base + SE_GENI_RX_FIFO0);
      }
      RxBuffer[Index] = (UINT8)(Fifo >> ((Index % 4) * 8));
    }
  }

  return EFI_SUCCESS;
}
