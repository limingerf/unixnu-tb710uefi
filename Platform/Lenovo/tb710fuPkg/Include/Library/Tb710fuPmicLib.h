/** @file
  TB710FU SPMI（PMIC 总线）只读访问库。

  设计约束：
    - 只实现仲裁器 v7 布局的“观测者读”（observer read），不写 PMIC 配置；
    - APID 由仲裁器映射表发现，只接受 write_ee 等于本执行环境的那一项；
    - 任何一步失败都向上返回错误，调用者必须 fail-closed；
    - 传输有界（默认 100000 次状态轮询），不会在固件里死循环。

  数据来源：
    - 寄存器布局：Linux drivers/spmi/spmi-pmic-arb.c（v7 路径）
      SPMI_MAPPING_TABLE_OFF = 0x2000 + 4*apid，PPID = (reg >> 8) & 0xFFF，
      IRQ owner = BIT(24)，owner 表 = cnfg + 0x700 + 4*apid，
      observer 通道偏移 = 0x8000*ee + 0x20*apid，
      reader 寄存器：CMD 0x00 / STATUS 0x08 / RDATA0 0x18 / RDATA1 0x1C。
    - 板级地址：0x0C400000 core、0x0C440000 observer、0x0C42D000 cnfg，
      EE 0（UniXNU-tb710fu 已记录证据）。

  版权: SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_PMIC_LIB_H_
#define TB710FU_PMIC_LIB_H_

#include <Uefi.h>

/**
  初始化 SPMI 仲裁器访问层。重复调用是安全的（已初始化直接返回成功）。

  @retval EFI_SUCCESS            仲裁器可用，映射表已建立。
  @retval EFI_NOT_READY          MMIO 读回仲裁器版本不合法（可能未被 ABL 映射）。
  @retval EFI_UNSUPPORTED        仲裁器版本不是 v7。
  @retval EFI_OUT_OF_RESOURCES   映射表分配失败。
**/
EFI_STATUS
EFIAPI
Tb710fuPmicInitialize (
  VOID
  );

/**
  查询当前是否已完成初始化且仲裁器可用。

  @retval TRUE   可以读取 PMIC 寄存器。
  @retval FALSE  不可读取，调用者应显示“不可用”，不得伪造数据。
**/
BOOLEAN
EFIAPI
Tb710fuPmicIsReady (
  VOID
  );

/**
  读取 PMIC 8 位寄存器。

  @param[in]  Sid     SPMI 从设备号（0..15）。
  @param[in]  Addr    外设寄存器完整地址（外设基址 + 偏移），例如 0x1304。
  @param[out] Value   读回值。

  @retval EFI_SUCCESS            读取成功。
  @retval EFI_NOT_FOUND          该 (Sid, 外设) 没有属于本 EE 的 APID。
  @retval EFI_DEVICE_ERROR       总线报告 fail/dropped。
  @retval EFI_ACCESS_DENIED      总线报告 denied（该通道不属于本 EE）。
  @retval EFI_TIMEOUT            状态位在轮询上限内没有置 DONE。
**/
/**
  写 PMIC 8 位寄存器。
  仅允许写当前 EE 拥有的 APID；其他 EE 的寄存器返回 EFI_ACCESS_DENIED。
**/
EFI_STATUS
EFIAPI
Tb710fuPmicWrite8 (
  IN UINT8  Sid,
  IN UINT16 Addr,
  IN UINT8  Value
  );

/**
  写 PMIC 16 位寄存器（两个连续字节，小端）。
**/
EFI_STATUS
EFIAPI
Tb710fuPmicWrite16 (
  IN UINT8  Sid,
  IN UINT16 Addr,
  IN UINT16 Value
  );

EFI_STATUS
EFIAPI
Tb710fuPmicRead8 (
  IN  UINT8  Sid,
  IN  UINT16 Addr,
  OUT UINT8  *Value
  );

/**
  读取 PMIC 16 位寄存器（两个连续字节，小端）。

  参数与错误码同 Tb710fuPmicRead8。
**/
EFI_STATUS
EFIAPI
Tb710fuPmicRead16 (
  IN  UINT8  Sid,
  IN  UINT16 Addr,
  OUT UINT16 *Value
  );

/**
  返回仲裁器版本寄存器原值，便于日志与诊断。
**/
UINT32
EFIAPI
Tb710fuPmicVersion (
  VOID
  );

/**
  返回已发现的 APID 数量（映射表条目数）。
**/
UINT32
EFIAPI
Tb710fuPmicApidCount (
  VOID
  );

#endif // TB710FU_PMIC_LIB_H_
