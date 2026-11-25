# 电池电压：从 vendor_dlkm 得到的真实通道

## 结论

原实现读 `PMIC SID7 + 0x1000 + 0xA0` 的“充电器块 VBAT”是**猜的，且大概率不对**。
`vendor_dlkm.img`（120 MB，ext4）里的模块说明：

- `qti_battery_charger.ko` — 通过 QTI glink/ADSP 取电池信息，不直接读 SPMI；
- `qcom-spmi-adc5-gen3.ko` — 真正直读 SPMI 的 ADC 驱动，字符串里含 `vbat_sns`；
- 没有 `smb5`/`qpnp-charger` 之类模块。

## PM8550B ADC5 Gen3 事实

来自 `dt-bindings/iio/qcom,spmi-adc5-gen3-pm8550b.h`（Samsung SM8650 vendor 内核）：

| 通道 | 虚拟地址 |
|---|---|
| VBAT_SNS_QBG（电量计侧） | `SID 7 << 8 | 0x8F` |
| VBAT_SNS_CHGR（充电器侧） | `SID 7 << 8 | 0x94` |
| VBAT_2S_MID_QBG | `0x96` |
| VBAT_2S_MID_CHGR | `0x9D` |
| VPH_PWR | `0x8E` |

- SPMI SID = 7，ADC SDAM0 = `0x9000`（`vadc@9000`，第二块 TM 在 `0x9100`）
- `vbat_sns_qbg` 的设备树属性：`qcom,pre-scaling = <1 3>`（1/3 分压）
- 换算：`mV = code * 1.875 V * 3 / 4096`（ADC5 Gen3 参考 1.875 V）

## ADC5 Gen3 读取时序（Linux `qcom-spmi-adc5-gen3.c`）

1. 轮询 `0x45`(HS) 直到 `0x01`（ready）
2. 读 7 字节配置 `0x4F..0x55`（SID/PERPH_CH/TIMER/DIG_PARAM/FAST_AVG/CH_SEL/DELAY）
3. 改 `SID`、`PERPH_CH=0x80`（请求位）、`TIMER=0x01`（立即）、`CH_SEL=通道`
4. 写 `0xE5 = 0x01` 触发转换
5. 轮询 `0x46`(STATUS1) 的 `BIT0`(EOC)，最长 500 ms
6. 读 `0x5C/0x5D` 小端原始码
7. 清 `0x4A=1`、`0x50=0`、`0xE5=1`

监听模式（中断）在 UEFI 里不实现，用轮询。

## UEFI 侧实现

- `Library/Tb710fuPmicLib` 新增 SPMI **写**支持：
  - v7 读写通道偏移 `0x1000 * APID`，基址 `PcdSpmiChannelsBase = 0x0C500000`
    （`sm8650.dtsi` 的 `chnls` 段）
  - 写命令 opcode `0xE`，数据写 `WDATA0(0x10)`，状态轮询同 observer
  - 仍只允许写“本 EE 拥有”的 APID
- `Tb710fuBatteryDxe` 改为 ADC5 读取：
  - 先试 `0x94`（充电器侧），失败/全 1 再试 `0x8F`（电量计侧）
  - 原始码 → mV：`code * 1875 * 3 / 4096`
  - CDC“串口诊断”会打印 `0x94/0x8F/0x8E/0x9D` 四个通道的 raw 与换算值
- 旧的 `0x1000 + 0xA0` 读取已删除。

## 仍需实机确认

- ADC APID 是否属于 EE0；若属于 ADSP 的 EE，写配置会返回 `EFI_ACCESS_DENIED`，
  诊断串口会直接显示。
- 电池是 1S 还是 2S：若四个通道换算都落在 5.2 V 以上，说明是 2S，需要改分压/量程假设。
- 充电状态寄存器仍未定位；`qti_battery_charger` 走 glink，UEFI 预启动拿不到。
