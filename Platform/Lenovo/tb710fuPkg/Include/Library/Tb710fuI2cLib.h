/** @file
  TB710FU GENI I2C（FIFO/PIO 模式）最小实现。

  用途：面板偏压 AW37504（i2c6@0x3E）与背光 SY7758（i2c6@0x2E）的寄存器访问。
  寄存器定义依据 Linux `drivers/i2c/busses/i2c-qcom-geni.c` 与 `geni-se.h`；
  i2c6 基址 0x00A98000 来自 sm8650.dtsi（qup1_se6，SCL/SDA = GPIO 56/57）。

  限制：只做 7 位地址、单次读写，不做 DMA / GPI；引脚功能依赖 ABL 或安卓
  已把 GPIO56/57 配成 qup1_se6（本库不重配 TLMM）。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_I2C_LIB_H_
#define TB710FU_I2C_LIB_H_

#include <Uefi.h>

EFI_STATUS
EFIAPI
Tb710fuI2cInitialize (
  IN UINTN   Base,
  IN UINT32  SclHz
  );

EFI_STATUS
EFIAPI
Tb710fuI2cWrite (
  IN UINTN        Base,
  IN UINT8        SlaveAddress,
  IN CONST UINT8  *Buffer,
  IN UINTN        Length
  );

EFI_STATUS
EFIAPI
Tb710fuI2cRead (
  IN  UINTN  Base,
  IN  UINT8  SlaveAddress,
  OUT UINT8  *Buffer,
  IN  UINTN  Length
  );

EFI_STATUS
EFIAPI
Tb710fuI2cReadRegister (
  IN  UINTN  Base,
  IN  UINT8  SlaveAddress,
  IN  UINT8  Register,
  OUT UINT8  *Value
  );

EFI_STATUS
EFIAPI
Tb710fuI2cWriteRegister (
  IN UINTN  Base,
  IN UINT8  SlaveAddress,
  IN UINT8  Register,
  IN UINT8  Value
  );

#endif
