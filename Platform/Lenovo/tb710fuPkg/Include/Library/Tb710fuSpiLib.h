/** @file
  TB710FU QUPv3 GENI SPI 主控库（PIO/FIFO 模式，轮询完成）。

  仅供板载 NT36532 触控使用：单次传输不超过 FIFO 深度，不启用 DMA 与中断。

  依据：
    - 寄存器布局：Linux include/linux/soc/qcom/geni-se.h
      （GENI_OUTPUT_CTRL 0x24、SE_GENI_STATUS 0x40、GENI_SER_M_CLK_CFG 0x48、
        SE_GENI_CFG_SEQ_START 0x84、SE_GENI_M_CMD0 0x600、
        SE_GENI_M_IRQ_STATUS 0x610、SE_GENI_TX_FIFOn 0x700、
        SE_GENI_RX_FIFOn 0x780、SE_GENI_M_GP_LENGTH 0x910）
      与 drivers/spi/spi-geni-qcom.c
      （SE_SPI_WORD_LEN 0x268、SE_SPI_TX_TRANS_LEN 0x26C、
        SE_SPI_RX_TRANS_LEN 0x270、SE_SPI_TRANS_CFG 0x25C、
        M_OPCODE_SHFT 27；SPI_TX_ONLY=1、SPI_RX_ONLY=2、SPI_TX_RX=7）
    - 实例地址：sm8650.dtsi spi4 = 0x00A90000/0x4000，GIC_SPI 357，
      pinmux MISO gpio48 / MOSI gpio49 / CLK gpio50 / CS gpio51，
      function qup1_se4。

  失败语义：GENI 时钟若仍被 ABL 关闭，状态寄存器会停在“命令未完成”，
  这里返回 EFI_TIMEOUT，触控驱动据此禁用触控而不影响按键菜单。

  版权: SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_SPI_LIB_H_
#define TB710FU_SPI_LIB_H_

#include <Uefi.h>

/**
  初始化 GENI SE 为 SPI 主控（8 位字长、模式 0、CS 由硬件切换）。

  @param[in] Base        SE 基址（PcdTouchSpiBase）。
  @param[in] FrequencyHz 目标时钟（信息性；分频按 SE 输入时钟估算）。

  @retval EFI_SUCCESS      初始化完成。
  @retval EFI_NOT_READY    GENI 硬件不可识别（读回全 0 或全 1）。
  @retval EFI_TIMEOUT      命令序列启动失败。
**/
EFI_STATUS
EFIAPI
Tb710fuSpiInitialize (
  IN UINTN  Base,
  IN UINT32 FrequencyHz
  );

/**
  一次全双工传输（CS 自动拉低/释放）。

  @param[in]  Base      SE 基址。
  @param[in]  TxBuffer  发送缓冲，可为 NULL（纯读）。
  @param[in]  TxLength  发送字节数，0..FIFO 深度。
  @param[out] RxBuffer  接收缓冲，可为 NULL（纯写）。
  @param[in]  RxLength  接收字节数，0..FIFO 深度。

  @retval EFI_SUCCESS      传输完成。
  @retval EFI_TIMEOUT      命令未在轮询上限内完成。
  @retval EFI_DEVICE_ERROR 硬件报告命令失败。
**/
EFI_STATUS
EFIAPI
Tb710fuSpiTransfer (
  IN  UINTN       Base,
  IN  CONST UINT8 *TxBuffer OPTIONAL,
  IN  UINTN       TxLength,
  OUT UINT8       *RxBuffer OPTIONAL,
  IN  UINTN       RxLength
  );

/**
  切换 SPI CPOL/CPHA 模式（Mode 0 = 0/0，Mode 3 = 1/1）。
**/
VOID
EFIAPI
Tb710fuSpiSetMode (
  IN UINTN    Base,
  IN BOOLEAN  Cpol,
  IN BOOLEAN  Cpha
  );

/**
  查询初始化是否成功过。
**/
BOOLEAN
EFIAPI
Tb710fuSpiIsReady (
  IN UINTN Base
  );

#endif // TB710FU_SPI_LIB_H_
