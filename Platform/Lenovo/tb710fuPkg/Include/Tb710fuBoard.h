/** @file
  TB710FU 板级常量。

  本文件的每一个数值都标注了来源与可信度：

  [DTS]   来自同机 Linux 设备树
          SpendyYT/tb710fu-linux@4d04410798b538fbe4b50664e3a66d9500a2ed31
          arch/arm64/boot/dts/qcom/sm8650-lenovo-tb710fu.dts
  [FDT]   来自本机 TWRP 镜像内嵌 FDT 的解码记录（UniXNU-tb710fu 仓库取证）
  [EVID]  来自已记录的实机观测（GPT 头校验、slot-retry-count 等）
  [SPEC]  来自芯片/协议公开规格（UFSHCI、DWC3、SPMI、GPT）
  [TBD]   尚无实机证据，取值必须视为待标定；对应驱动在读到不合理值时
          必须 fail-closed（报不可用），不得据此显示伪造数据。

  版权: SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_BOARD_H_
#define TB710FU_BOARD_H_

//
// ============================ 平台身份 ============================
//
#define TB710FU_BOARD_NAME          "TB710FU"
#define TB710FU_BOARD_VENDOR        "Lenovo"
#define TB710FU_BOARD_PRODUCT       "Xiaoxin Pad Pro GT"
#define TB710FU_SOC_NAME            "SM8650Q-AB"
#define TB710FU_SOC_FAMILY          "pineapple"

//
// ============================ 内存布局 ============================
//
// [FDT]/[EVID] FD 必须落在 0xA7100000，长度 0x300000，与 UniXNU 的
// board.toml fd 字段以及历史云构建产物一致。
//
#define TB710FU_FD_BASE             0xA7100000ULL
#define TB710FU_FD_SIZE             0x00300000U

//
// [FDT] 显示保留区，ABL 已在此区域建立扫描输出。
//
#define TB710FU_DISPLAY_RESERVED_BASE   0xD5100000ULL
#define TB710FU_DISPLAY_RESERVED_SIZE   0x02B00000U

//
// ============================ 中断控制器 ============================
//
// [FDT] GICD 0x17100000/0x10000，GICR 0x17180000/0x200000，stride 0x40000。
//
#define TB710FU_GICD_BASE           0x17100000U
#define TB710FU_GICR_BASE           0x17180000U
#define TB710FU_GICR_STRIDE         0x00040000U

//
// ============================ 显示（NT36532 双 DSI DSC） ============================
//
// [DTS] panel compatible "lenovo,nt36532-wqhd"，3200x2000，双 DSI + DSC。
// [DTS] 背光/偏压：SY7758 @ i2c2/i2c6 0x2E，AW37504 @ i2c6 0x3E，
//       TLMM 90/91 为偏压复位。UEFI 阶段不写这些器件，
//       只复用 ABL 已建立的扫描输出。
//
#define TB710FU_PANEL_WIDTH         3200U
#define TB710FU_PANEL_HEIGHT        2000U
#define TB710FU_PANEL_BPP           32U
#define TB710FU_PANEL_STRIDE        (TB710FU_PANEL_WIDTH * (TB710FU_PANEL_BPP / 8))

//
// ============================ 按键（SPMI PMIC） ============================
//
// [DTS] 音量上：pm8550_gpios 6，GPIO_ACTIVE_LOW。
// [EVID] PM8550 SID 1，GPIO6 外设 0x88 + 6 - 1 = 0x8D，bit0 为 active-low。
// [EVID] PMK8550 SID 0，PON status 外设 0x13（0x1300），
//        bit7 = 电源键，bit6 = resin（音量下）。
// [EVID] SM8650 SPMI 仲裁器 core 0x0C400000、observer 0x0C440000、EE 0；
//        ownership window 0x0C42D000。
//
#define TB710FU_SPMI_ARBITER_CORE   0x0C400000ULL
#define TB710FU_SPMI_ARBITER_OBS    0x0C440000ULL
#define TB710FU_SPMI_OWN_WINDOW     0x0C42D000ULL
#define TB710FU_SPMI_EE             0U

#define TB710FU_PMK8550_SID             0U
#define TB710FU_PMK8550_PON_PERIPH      0x1300U
#define TB710FU_PM8550_GPIO_SID         1U
#define TB710FU_PM8550_VOLUP_PERIPH     0x008DU

#define TB710FU_PON_STATUS_POWER_BIT    7U
#define TB710FU_PON_STATUS_RESIN_BIT    6U
#define TB710FU_GPIO6_VOLUP_BIT         0U

//
// ============================ 电池 / 充电 ============================
//
// [DTS] 本机设备树没有独立的电量计/充电器节点，电源信息由 PM8550 /
//       PM8550B 的 SPMI 充电器块提供，因此 UEFI 侧只能走 SPMI。
// [DTS] 充电 PMIC 是 PM8550B：sm8650-lenovo-tb710fu.dts 引用 pm8550b.dtsi，
//       其中 `pmic@7`（reg = <0x7 SPMI_USID>）即 PM8550B，故 SID = 7。
// [推断] 充电外设基址 0x1000 是 Qualcomm PMIC charger 块的通用布局，
//       主线没有直接用 SPMI 读充电器的驱动（走 pmic-glink 由 ADSP 提供），
//       所以基址与寄存器偏移仍无逐板证据。驱动必须对读回值做合理性检查
//       （2.5V..5.2V），否则报"不可用"，不编造数值。
//
#define TB710FU_PMIC_CHARGER_SID        7U
#define TB710FU_PMIC_CHARGER_BASE       0x1000U

//
// PMIC 充电器块寄存器（Qualcomm PMIC charger 通用布局，[TBD] 待标定）。
//
#define TB710FU_CHGR_VBAT_ADC           (TB710FU_PMIC_CHARGER_BASE + 0x0A0)  // 电池电压 ADC
#define TB710FU_CHGR_VBAT_ADC_LSB_MV    1250U                                 // 1/8 mV? 以驱动换算表为准
#define TB710FU_CHGR_STATUS             (TB710FU_PMIC_CHARGER_BASE + 0x010)  // 充电状态
#define TB710FU_CHGR_INT_RT_STS         (TB710FU_PMIC_CHARGER_BASE + 0x030)  // 实时状态
#define TB710FU_CHGR_VBUS_STS_BIT       0x01U                                 // VBUS 存在
#define TB710FU_CHGR_CHG_STS_MASK       0x06U                                 // 充电中位段

#define TB710FU_BATT_MIN_MV             2500U
#define TB710FU_BATT_MAX_MV             5200U

//
// ============================ UFS ============================
//
// [FDT] 控制器 0x01D84000/0x3000（qcom,sm8650-ufshc）。
// [FDT] PHY 0x01D80000/0x2000，两条 lane。
// [FDT] Apps SMMU stream ID 0x60。
// [EVID] 逻辑块 4096 字节；userdata = /dev/block/sda14。
// [SPEC] UFSHCI 3.x 寄存器布局（见下方 UFSHC_* 定义）。
// [TBD] PHY 时序与 GCC 时钟所有权：驱动只读当前状态，不写 PHY 调优表。
//
#define TB710FU_UFS_HC_BASE         0x01D84000ULL
#define TB710FU_UFS_HC_SIZE         0x3000U
#define TB710FU_UFS_PHY_BASE        0x01D80000ULL
#define TB710FU_UFS_SID             0x60U
#define TB710FU_UFS_BLOCK_SIZE      4096U

//
// GCC（时钟控制）基址，[FDT] 0x00100000。
// UFS PHY GDSCR 0x77004，memory-PHY GDSCR 0x9E000；
// AXI/AHB/TX/RX/UniPro/ICE/PHY-AUX 分支见 0x77018..0x770E4。
//
#define TB710FU_GCC_BASE            0x00100000ULL
#define TB710FU_GCC_UFS_PHY_GDSCR   0x00077004U
#define TB710FU_GCC_UFS_MEM_GDSCR   0x0009E000U

//
// ============================ USB DWC3 ============================
//
// [FDT] DWC3 0x0A600000/0x200000，dr_mode = "otg"，Apps SMMU SID 0x40，
//       child stream ID 0x40，atomic DMA。
// [SPEC] DWC3 设备模式寄存器布局见下方 DWC3_* 定义。
//
#define TB710FU_DWC3_BASE           0x0A600000ULL
#define TB710FU_DWC3_SIZE           0x00200000U
#define TB710FU_USB_SID             0x40U
#define TB710FU_USB_VID             0x2717U
#define TB710FU_USB_PID             0x710FU

//
// ============================ 触控 ============================
//
// [DTS] SPI4 上 novatek,NVT-ts-spi，spi-max-frequency 9.6MHz，
//       irq-gpios = <&tlmm 162 GPIO_ACTIVE_HIGH>，
//       固件名 novatek/novatek_nt36532_fw.bin。
// [TBD] QUPv3 SPI4 的寄存器基址在公开资料中未逐板固定，
//       默认 0x00A90000，驱动以 PCD 覆盖并在握手失败时禁用触控，
//       不影响按键菜单。
//
#define TB710FU_TOUCH_SPI_BASE      0x00A90000ULL
#define TB710FU_TOUCH_IRQ_GPIO      162U
#define TB710FU_TOUCH_SPI_HZ        9600000U
#define TB710FU_TOUCH_MAX_X         3200U
#define TB710FU_TOUCH_MAX_Y         2000U

//
// NT36532（Novatek NT36xxx 系列）协议常量
//
#define NT36532_CMD_READ_IRQ_FLAG   0x01U   // 读中断标志
#define NT36532_CMD_READ_ABD_PKT    0x02U   // 读 ABD 报告
#define NT36532_CMD_READ_ID         0x04U   // 读芯片 ID
#define NT36532_MAX_TOUCH_POINTS    10U

//
// ============================ 分区 / 双系统 ============================
//
// [EVID] A/B 槽位状态 = GPT 分区项 Attributes 的字节 6（bits 55:48，
//        AOSP hardware/qcom/bootctrl/gpt-utils.h）：
//        bits 49:48 = priority (0..3)
//        bit  50    = active (0x04 << 48)
//        bits 53:51 = tries remaining (0..7)
//        bit  54    = boot successful (0x40 << 48)
//        bit  55    = unbootable (0x80 << 48)
//        实机 GPT 读回：A=0x73 (active=0, succ=1), B=0x27 (active=1, tries=4)。
// [EVID] misc 分区没有 bootloader_control（magic "BCBT" 0x42414342），
//        只有 command = "bootonce-bootloader"。
// [SPEC] UFS 额外需要切 boot LUN：0 = NORMAL_BOOT，1 = BACKUP_BOOT。
//
#define TB710FU_AB_ATTR_PRIORITY_MASK   (0x03ULL << 48)
#define TB710FU_AB_ATTR_SLOT_ACTIVE     (0x04ULL << 48)
#define TB710FU_AB_ATTR_RETRY_MASK      (0x07ULL << 51)
#define TB710FU_AB_ATTR_RETRY_DEFAULT   (0x07ULL << 51)
#define TB710FU_AB_ATTR_UNBOOTABLE      (0x80ULL << 48)

//
// 需要一起切换的 A/B 分区名前缀（与 AOSP bootctl pt_list 对齐）
//
#define TB710FU_AB_PREFIX_BOOT          "boot"
#define TB710FU_AB_PREFIX_INIT_BOOT     "init_boot"
#define TB710FU_AB_PREFIX_VENDOR_BOOT   "vendor_boot"
#define TB710FU_AB_PREFIX_RECOVERY      "recovery"
#define TB710FU_AB_PREFIX_DTBO          "dtbo"
#define TB710FU_AB_PREFIX_VBMETA        "vbmeta"
#define TB710FU_AB_PREFIX_VBMETA_SYSTEM "vbmeta_system"
#define TB710FU_AB_PREFIX_VBMETA_VENDOR "vbmeta_vendor"
#define TB710FU_AB_PREFIX_UEFI          "uefi"
#define TB710FU_AB_PREFIX_SYSTEM        "system"
#define TB710FU_AB_PREFIX_VENDOR        "vendor"
#define TB710FU_AB_PREFIX_PRODUCT       "product"
#define TB710FU_AB_PREFIX_ODM           "odm"

#define TB710FU_UEFI_VARIABLE_NAME      L"Tb710fuOneShotSlot"

#endif // TB710FU_BOARD_H_
