/** @file
  TB710FU GENI I2C（FIFO/PIO 模式）最小实现。

  与 Tb710fuSpiLib 同一套 GENI 基址布局：
    GENI_FORCE_DEFAULT_REG 0x020
    GENI_OUTPUT_CTRL       0x024
    SE_GENI_STATUS         0x040
    GENI_SER_M_CLK_CFG     0x048
    SE_GENI_CLK_SEL        0x07C
    SE_GENI_M_CMD0         0x600
    SE_GENI_M_CMD_CTRL_REG 0x604
    SE_GENI_M_IRQ_STATUS   0x610
    SE_GENI_M_IRQ_CLEAR    0x618
    SE_GENI_TX_FIFO0       0x700
    SE_GENI_RX_FIFO0       0x780
    SE_GENI_DMA_MODE_EN    0x258
  以及 I2C 专用：
    SE_I2C_TX_TRANS_LEN    0x26C
    SE_I2C_RX_TRANS_LEN    0x270
    SE_I2C_SCL_COUNTERS    0x278

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/Tb710fuI2cLib.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>

#define GENI_FORCE_DEFAULT_REG        0x0020U
#define GENI_OUTPUT_CTRL              0x0024U
#define SE_GENI_STATUS                0x0040U
#define GENI_SER_M_CLK_CFG            0x0048U
#define SE_GENI_CLK_SEL               0x007CU
#define SE_GENI_DMA_MODE_EN           0x0258U
#define SE_I2C_TX_TRANS_LEN           0x026CU
#define SE_I2C_RX_TRANS_LEN           0x0270U
#define SE_I2C_SCL_COUNTERS           0x0278U
#define SE_GENI_M_CMD0                0x0600U
#define SE_GENI_M_CMD_CTRL_REG        0x0604U
#define SE_GENI_M_IRQ_STATUS          0x0610U
#define SE_GENI_M_IRQ_EN              0x0614U
#define SE_GENI_M_IRQ_CLEAR           0x0618U
#define SE_GENI_TX_FIFO0              0x0700U
#define SE_GENI_RX_FIFO0              0x0780U
#define SE_GENI_TX_FIFO_STATUS        0x0800U
#define SE_GENI_RX_FIFO_STATUS        0x0804U

#define GENI_IO_MUX_0_EN              BIT0
#define START_TRIGGER                 BIT0
#define SER_CLK_EN                    BIT0
#define CLK_DIV_SHFT                  4U

#define M_CMD_DONE                    BIT0
#define M_CMD_OVERRUN                 BIT1
#define M_ILLEGAL_CMD                 BIT2
#define M_CMD_FAILURE                 BIT3
#define M_CMD_CANCEL                  BIT4
#define M_CMD_ABORT                   BIT5
#define M_RX_FIFO_RD_ERR              BIT24
#define M_RX_FIFO_WR_ERR              BIT25

#define M_OPCODE_SHFT                 27U
#define I2C_WRITE_OP                  1U
#define I2C_READ_OP                   2U
#define PRE_CMD_DELAY                 BIT0
#define STOP_STRETCH                  BIT2
#define SLV_ADDR_SHFT                 9U

#define POLL_LIMIT                    200000U
#define MAX_XFER_BYTES                16U

//
// SCL 计数器：源时钟 19.2 MHz，400 kHz（div=2，high=5，low=11，cycle=22）
//
#define I2C_SCL_HIGH_CNT              5U
#define I2C_SCL_LOW_CNT               11U
#define I2C_SCL_CYCLE_CNT             22U
#define I2C_CLK_DIV                   2U

STATIC BOOLEAN  mI2cReady = FALSE;
STATIC UINTN    mI2cBase  = 0;

STATIC
EFI_STATUS
WaitCommandDone (
  IN UINTN  Base
  )
{
  UINTN   Poll;
  UINT32  Irq;

  for (Poll = 0; Poll < POLL_LIMIT; Poll++) {
    Irq = MmioRead32 (Base + SE_GENI_M_IRQ_STATUS);
    if ((Irq & (M_CMD_DONE | M_CMD_FAILURE | M_ILLEGAL_CMD | M_CMD_ABORT |
                M_CMD_OVERRUN | M_RX_FIFO_RD_ERR | M_RX_FIFO_WR_ERR)) != 0)
    {
      MmioWrite32 (Base + SE_GENI_M_IRQ_CLEAR, Irq);
      if ((Irq & (M_CMD_FAILURE | M_ILLEGAL_CMD | M_CMD_ABORT |
                  M_CMD_OVERRUN | M_RX_FIFO_RD_ERR | M_RX_FIFO_WR_ERR)) != 0)
      {
        DEBUG ((DEBUG_WARN, "Tb710fuI2c: 命令失败，IRQ 0x%x\n", Irq));
        return EFI_DEVICE_ERROR;
      }
      return EFI_SUCCESS;
    }
    MicroSecondDelay (1);
  }

  DEBUG ((DEBUG_WARN, "Tb710fuI2c: 命令超时，IRQ 0x%x\n", MmioRead32 (Base + SE_GENI_M_IRQ_STATUS)));
  return EFI_TIMEOUT;
}

STATIC
VOID
StartCommand (
  IN UINTN   Base,
  IN UINT32  Opcode,
  IN UINT8   SlaveAddress
  )
{
  UINT32  Param;

  Param = ((UINT32)(SlaveAddress & 0x7FU) << SLV_ADDR_SHFT) | STOP_STRETCH;

  MmioWrite32 (Base + SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFFU);
  MmioWrite32 (Base + SE_GENI_M_CMD0, (Opcode << M_OPCODE_SHFT) | Param);
  MmioWrite32 (Base + SE_GENI_M_CMD_CTRL_REG, START_TRIGGER);
}

EFI_STATUS
EFIAPI
Tb710fuI2cInitialize (
  IN UINTN   Base,
  IN UINT32  SclHz
  )
{
  UINT32  Rev;
  UINT32  Counters;

  (VOID)SclHz;   // 本实现固定 400 kHz

  if (Base == 0) {
    return EFI_INVALID_PARAMETER;
  }

  Rev = MmioRead32 (Base + 0x68);   // GENI_FW_REVISION_RO
  if ((Rev == 0) || (Rev == 0xFFFFFFFFU)) {
    DEBUG ((DEBUG_WARN, "Tb710fuI2c: GENI 版本不可读（0x%x）\n", Rev));
    return EFI_NOT_READY;
  }

  MmioWrite32 (Base + GENI_FORCE_DEFAULT_REG, 0);
  MmioWrite32 (Base + SE_GENI_DMA_MODE_EN, 0);
  MmioWrite32 (Base + GENI_OUTPUT_CTRL, GENI_IO_MUX_0_EN);

  MmioWrite32 (Base + SE_GENI_CLK_SEL, 0);
  MmioWrite32 (Base + GENI_SER_M_CLK_CFG, (I2C_CLK_DIV << CLK_DIV_SHFT) | SER_CLK_EN);

  Counters = (I2C_SCL_HIGH_CNT << 20) | (I2C_SCL_LOW_CNT << 10) | I2C_SCL_CYCLE_CNT;
  MmioWrite32 (Base + SE_I2C_SCL_COUNTERS, Counters);

  // 只使能完成与错误位，轮询时用
  MmioWrite32 (Base + SE_GENI_M_IRQ_EN, 0xFFFFFFFFU);
  MmioWrite32 (Base + SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFFU);

  mI2cBase  = Base;
  mI2cReady = TRUE;

  DEBUG ((DEBUG_INFO, "Tb710fuI2c: SE 0x%lx 就绪，版本 0x%x，400 kHz\n", (UINT64)Base, Rev));
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
Tb710fuI2cWrite (
  IN UINTN        Base,
  IN UINT8        SlaveAddress,
  IN CONST UINT8  *Buffer,
  IN UINTN        Length
  )
{
  UINTN   Index;
  UINTN   First;
  UINT32  FifoStatus;
  UINT32  Timeout;

  if (!mI2cReady || (Base != mI2cBase)) {
    return EFI_NOT_READY;
  }
  if ((Buffer == NULL) || (Length == 0) || (Length > MAX_XFER_BYTES)) {
    return EFI_INVALID_PARAMETER;
  }

  MmioWrite32 (Base + SE_I2C_TX_TRANS_LEN, (UINT32)Length);
  MmioWrite32 (Base + SE_I2C_RX_TRANS_LEN, 0);

  //
  // GENI FIFO 深度通常为 8。Length > 8 时，先把前 8 字节压入 FIFO 并启动命令，
  // 命令运行后 FIFO 才会排空，再继续填剩余字节；否则会在启动前死等空位。
  //
  First = MIN (Length, 8);
  for (Index = 0; Index < First; Index++) {
    MmioWrite32 (Base + SE_GENI_TX_FIFO0, Buffer[Index]);
  }

  StartCommand (Base, I2C_WRITE_OP, SlaveAddress);

  for (; Index < Length; Index++) {
    Timeout = 100000;
    do {
      FifoStatus = MmioRead32 (Base + SE_GENI_TX_FIFO_STATUS) & 0x1FU;
      if (FifoStatus < 8) {
        break;
      }
    } while (--Timeout != 0);
    if (Timeout == 0) {
      return EFI_TIMEOUT;
    }
    MmioWrite32 (Base + SE_GENI_TX_FIFO0, Buffer[Index]);
  }

  return WaitCommandDone (Base);
}

EFI_STATUS
EFIAPI
Tb710fuI2cRead (
  IN  UINTN  Base,
  IN  UINT8  SlaveAddress,
  OUT UINT8  *Buffer,
  IN  UINTN  Length
  )
{
  EFI_STATUS  Status;
  UINTN       Index;

  if (!mI2cReady || (Base != mI2cBase)) {
    return EFI_NOT_READY;
  }
  if ((Buffer == NULL) || (Length == 0) || (Length > MAX_XFER_BYTES)) {
    return EFI_INVALID_PARAMETER;
  }

  MmioWrite32 (Base + SE_I2C_TX_TRANS_LEN, 0);
  MmioWrite32 (Base + SE_I2C_RX_TRANS_LEN, (UINT32)Length);

  StartCommand (Base, I2C_READ_OP, SlaveAddress);
  Status = WaitCommandDone (Base);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < Length; Index++) {
    Buffer[Index] = (UINT8)MmioRead32 (Base + SE_GENI_RX_FIFO0);
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
Tb710fuI2cReadRegister (
  IN  UINTN  Base,
  IN  UINT8  SlaveAddress,
  IN  UINT8  Register,
  OUT UINT8  *Value
  )
{
  EFI_STATUS  Status;

  Status = Tb710fuI2cWrite (Base, SlaveAddress, &Register, 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return Tb710fuI2cRead (Base, SlaveAddress, Value, 1);
}

EFI_STATUS
EFIAPI
Tb710fuI2cWriteRegister (
  IN UINTN  Base,
  IN UINT8  SlaveAddress,
  IN UINT8  Register,
  IN UINT8  Value
  )
{
  UINT8  Payload[2];

  Payload[0] = Register;
  Payload[1] = Value;
  return Tb710fuI2cWrite (Base, SlaveAddress, Payload, 2);
}
