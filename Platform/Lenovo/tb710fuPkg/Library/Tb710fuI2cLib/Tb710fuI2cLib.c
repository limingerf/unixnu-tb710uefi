/** @file
  TB710FU I2C 驱动库：支持 GENI FIFO 模式与 TLMM 开漏 GPIO Bit-Bang 模式。

  硬件实证（TB710FU SM8650Q-AB）：
    - i2c6 (0x00A98000, SE6: SY7758 背光 + AW37504 偏压) 与 i2c2 (0x00A88000, SE2)
      在芯片熔丝上设置了 GENI_IF_DISABLE (0x64) bit0 = 1（FIFO_IF_DISABLE），
      纯 GENI FIFO/PIO 必然失败；
    - 当检测到 FIFO_IF_DISABLE=1 时，自动切换到已实机验证的 TLMM 开漏 GPIO
      Bit-Bang I2C（i2c6 = GPIO 56 SDA / 57 SCL @ 0x0F138000；
      i2c2 = GPIO 40 SDA / 41 SCL @ 0x0F128000），每次传输后恢复原 TLMM 配置。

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
#define GENI_IF_DISABLE_RO            0x0064U
#define GENI_FW_REVISION_RO           0x0068U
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
#define STOP_STRETCH                  BIT2
#define SLV_ADDR_SHFT                 9U

#define POLL_LIMIT                    200000U
#define MAX_XFER_BYTES                16U

#define I2C_SCL_HIGH_CNT              5U
#define I2C_SCL_LOW_CNT               11U
#define I2C_SCL_CYCLE_CNT             22U
#define I2C_CLK_DIV                   2U

#define TB710FU_I2C6_BASE_ADDR        0x00A98000U
#define TB710FU_I2C2_BASE_ADDR        0x00A88000U
#define TB710FU_TLMM_I2C6_BASE        0x0F138000U  // GPIO 56 (SDA), GPIO 57 (SCL)
#define TB710FU_TLMM_I2C2_BASE        0x0F128000U  // GPIO 40 (SDA), GPIO 41 (SCL)
#define TLMM_GPIO_STRIDE              0x1000U
#define TLMM_GPIO_CFG                 0x0000U
#define TLMM_GPIO_IN_OUT              0x0004U
#define TLMM_CFG_OE                   BIT9

STATIC BOOLEAN  mI2cReady    = FALSE;
STATIC BOOLEAN  mUseBitBang  = FALSE;
STATIC UINTN    mI2cBase     = 0;
STATIC UINTN    mSdaPinBase  = 0;
STATIC UINTN    mSclPinBase  = 0;

//
// -------------------- TLMM 开漏 GPIO Bit-Bang I2C --------------------
//
STATIC
VOID
BbSdaHigh (
  VOID
  )
{
  // 输入态（OE=0, func=0, no-pull），由外部上拉电阻拉高
  MmioWrite32 (mSdaPinBase + TLMM_GPIO_CFG, 0);
  MemoryFence ();
}

STATIC
VOID
BbSdaLow (
  VOID
  )
{
  MmioWrite32 (mSdaPinBase + TLMM_GPIO_IN_OUT, 0);
  MmioWrite32 (mSdaPinBase + TLMM_GPIO_CFG, TLMM_CFG_OE);
  MemoryFence ();
}

STATIC
BOOLEAN
BbSdaIn (
  VOID
  )
{
  return (MmioRead32 (mSdaPinBase + TLMM_GPIO_IN_OUT) & BIT0) != 0;
}

STATIC
VOID
BbSclLow (
  VOID
  )
{
  MmioWrite32 (mSclPinBase + TLMM_GPIO_IN_OUT, 0);
  MmioWrite32 (mSclPinBase + TLMM_GPIO_CFG, TLMM_CFG_OE);
  MemoryFence ();
}

STATIC
BOOLEAN
BbSclHigh (
  VOID
  )
{
  UINTN  Wait;

  MmioWrite32 (mSclPinBase + TLMM_GPIO_CFG, 0);
  MemoryFence ();
  for (Wait = 0; Wait < 2000; Wait++) {
    if ((MmioRead32 (mSclPinBase + TLMM_GPIO_IN_OUT) & BIT0) != 0) {
      return TRUE;
    }
    MicroSecondDelay (1);
  }
  return FALSE;
}

STATIC
BOOLEAN
BbStart (
  VOID
  )
{
  BbSdaHigh ();
  if (!BbSclHigh ()) {
    return FALSE;
  }
  MicroSecondDelay (5);
  BbSdaLow ();
  MicroSecondDelay (5);
  BbSclLow ();
  MicroSecondDelay (5);
  return TRUE;
}

STATIC
VOID
BbStop (
  VOID
  )
{
  BbSdaLow ();
  MicroSecondDelay (5);
  (VOID)BbSclHigh ();
  MicroSecondDelay (5);
  BbSdaHigh ();
  MicroSecondDelay (5);
}

STATIC
BOOLEAN
BbWriteByte (
  IN UINT8  Byte
  )
{
  UINTN    Bit;
  BOOLEAN  Ack;

  for (Bit = 0; Bit < 8; Bit++) {
    if ((Byte & (0x80U >> Bit)) != 0) {
      BbSdaHigh ();
    } else {
      BbSdaLow ();
    }
    MicroSecondDelay (5);
    if (!BbSclHigh ()) {
      return FALSE;
    }
    MicroSecondDelay (5);
    BbSclLow ();
    MicroSecondDelay (2);
  }

  BbSdaHigh ();
  MicroSecondDelay (5);
  if (!BbSclHigh ()) {
    return FALSE;
  }
  MicroSecondDelay (3);
  Ack = !BbSdaIn ();
  MicroSecondDelay (2);
  BbSclLow ();
  MicroSecondDelay (5);
  return Ack;
}

STATIC
BOOLEAN
BbReadByte (
  OUT UINT8    *Out,
  IN  BOOLEAN  SendAck
  )
{
  UINTN  Bit;
  UINT8  Val;

  Val = 0;
  BbSdaHigh ();
  for (Bit = 0; Bit < 8; Bit++) {
    MicroSecondDelay (5);
    if (!BbSclHigh ()) {
      return FALSE;
    }
    MicroSecondDelay (3);
    Val = (UINT8)((Val << 1) | (BbSdaIn () ? 1U : 0U));
    MicroSecondDelay (2);
    BbSclLow ();
    MicroSecondDelay (2);
  }

  if (SendAck) {
    BbSdaLow ();
  } else {
    BbSdaHigh ();
  }
  MicroSecondDelay (5);
  if (!BbSclHigh ()) {
    return FALSE;
  }
  MicroSecondDelay (5);
  BbSclLow ();
  BbSdaHigh ();
  MicroSecondDelay (5);
  *Out = Val;
  return TRUE;
}

STATIC
EFI_STATUS
BbWriteBuffer (
  IN UINT8        SlaveAddress,
  IN CONST UINT8  *Buffer,
  IN UINTN        Length
  )
{
  UINT32      SavedSda;
  UINT32      SavedScl;
  UINTN       Index;
  EFI_STATUS  Status;

  SavedSda = MmioRead32 (mSdaPinBase + TLMM_GPIO_CFG);
  SavedScl = MmioRead32 (mSclPinBase + TLMM_GPIO_CFG);
  Status   = EFI_DEVICE_ERROR;

  if (BbStart () && BbWriteByte ((UINT8)(SlaveAddress << 1))) {
    Status = EFI_SUCCESS;
    for (Index = 0; Index < Length; Index++) {
      if (!BbWriteByte (Buffer[Index])) {
        Status = EFI_DEVICE_ERROR;
        break;
      }
    }
  }
  BbStop ();

  MmioWrite32 (mSdaPinBase + TLMM_GPIO_CFG, SavedSda);
  MmioWrite32 (mSclPinBase + TLMM_GPIO_CFG, SavedScl);
  MemoryFence ();
  return Status;
}

STATIC
EFI_STATUS
BbReadBuffer (
  IN  UINT8  SlaveAddress,
  OUT UINT8  *Buffer,
  IN  UINTN  Length
  )
{
  UINT32      SavedSda;
  UINT32      SavedScl;
  UINTN       Index;
  EFI_STATUS  Status;

  SavedSda = MmioRead32 (mSdaPinBase + TLMM_GPIO_CFG);
  SavedScl = MmioRead32 (mSclPinBase + TLMM_GPIO_CFG);
  Status   = EFI_DEVICE_ERROR;

  if (BbStart () && BbWriteByte ((UINT8)((SlaveAddress << 1) | 1U))) {
    Status = EFI_SUCCESS;
    for (Index = 0; Index < Length; Index++) {
      if (!BbReadByte (&Buffer[Index], (BOOLEAN)(Index + 1 < Length))) {
        Status = EFI_DEVICE_ERROR;
        break;
      }
    }
  }
  BbStop ();

  MmioWrite32 (mSdaPinBase + TLMM_GPIO_CFG, SavedSda);
  MmioWrite32 (mSclPinBase + TLMM_GPIO_CFG, SavedScl);
  MemoryFence ();
  return Status;
}

STATIC
EFI_STATUS
BbReadReg (
  IN  UINT8  SlaveAddress,
  IN  UINT8  Register,
  OUT UINT8  *Value
  )
{
  UINT32      SavedSda;
  UINT32      SavedScl;
  EFI_STATUS  Status;

  SavedSda = MmioRead32 (mSdaPinBase + TLMM_GPIO_CFG);
  SavedScl = MmioRead32 (mSclPinBase + TLMM_GPIO_CFG);
  Status   = EFI_DEVICE_ERROR;

  if (BbStart () &&
      BbWriteByte ((UINT8)(SlaveAddress << 1)) &&
      BbWriteByte (Register) &&
      BbStart () &&
      BbWriteByte ((UINT8)((SlaveAddress << 1) | 1U)) &&
      BbReadByte (Value, FALSE))
  {
    Status = EFI_SUCCESS;
  }
  BbStop ();

  MmioWrite32 (mSdaPinBase + TLMM_GPIO_CFG, SavedSda);
  MmioWrite32 (mSclPinBase + TLMM_GPIO_CFG, SavedScl);
  MemoryFence ();
  return Status;
}

//
// -------------------- GENI FIFO I2C --------------------
//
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
  UINT32  IfDisable;
  UINT32  Counters;

  (VOID)SclHz;

  if (Base == 0) {
    return EFI_INVALID_PARAMETER;
  }

  mUseBitBang = FALSE;
  mSdaPinBase = 0;
  mSclPinBase = 0;

  if (Base == TB710FU_I2C6_BASE_ADDR) {
    mSdaPinBase = TB710FU_TLMM_I2C6_BASE;
    mSclPinBase = TB710FU_TLMM_I2C6_BASE + TLMM_GPIO_STRIDE;
  } else if (Base == TB710FU_I2C2_BASE_ADDR) {
    mSdaPinBase = TB710FU_TLMM_I2C2_BASE;
    mSclPinBase = TB710FU_TLMM_I2C2_BASE + TLMM_GPIO_STRIDE;
  }

  // TB710FU i2c6/i2c2 的 GENI FIFO 被芯片熔丝禁用，直接使用已实机验证的 TLMM 开漏 GPIO Bit-Bang，
  // 避免未开 QUP1 时钟时触碰 0x00A98000 / 0x00A88000。
  if (mSdaPinBase != 0) {
    mI2cBase    = Base;
    mUseBitBang = TRUE;
    mI2cReady   = TRUE;
    DEBUG ((DEBUG_INFO, "Tb710fuI2c: SE 0x%lx 直接启用 TLMM GPIO Bit-Bang (0x%lx)\n",
            (UINT64)Base, (UINT64)mSdaPinBase));
    return EFI_SUCCESS;
  }

  Rev       = MmioRead32 (Base + GENI_FW_REVISION_RO);
  IfDisable = MmioRead32 (Base + GENI_IF_DISABLE_RO);

  // TB710FU i2c6/i2c2 的 FIFO_IF_DISABLE=1，优先切到已验证的 TLMM GPIO Bit-Bang
  if (((Rev == 0) || (Rev == 0xFFFFFFFFU) || ((IfDisable & BIT0) != 0)) &&
      (mSdaPinBase != 0))
  {
    mI2cBase    = Base;
    mUseBitBang = TRUE;
    mI2cReady   = TRUE;
    DEBUG ((DEBUG_INFO, "Tb710fuI2c: SE 0x%lx FIFO 禁用(0x%x)，启用 TLMM GPIO Bit-Bang (0x%lx)\n",
            (UINT64)Base, IfDisable, (UINT64)mSdaPinBase));
    return EFI_SUCCESS;
  }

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

  if (mUseBitBang) {
    return BbWriteBuffer (SlaveAddress, Buffer, Length);
  }

  MmioWrite32 (Base + SE_I2C_TX_TRANS_LEN, (UINT32)Length);
  MmioWrite32 (Base + SE_I2C_RX_TRANS_LEN, 0);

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

  if (mUseBitBang) {
    return BbReadBuffer (SlaveAddress, Buffer, Length);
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

  if (!mI2cReady || (Base != mI2cBase)) {
    return EFI_NOT_READY;
  }
  if (Value == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (mUseBitBang) {
    return BbReadReg (SlaveAddress, Register, Value);
  }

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
