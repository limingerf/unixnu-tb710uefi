# TB710FU 面板自初始化：DSI 侧已知事实

本文只收录**有出处**的硬件事实，供 `Tb710fuPanelInit`（待建）使用。
来源：
- `arch/arm64/boot/dts/qcom/sm8650.dtsi`（SpendyYT/tb710fu-linux）
- `drivers/gpu/drm/msm/dsi/dsi_host.c`、`dsi/phy/dsi_phy.c`、`dsi/phy/dsi_phy_7nm.c`
  在 MeteoricmeteorLL/tb710fu-linux 的实机可启动补丁 `TB710FU-full-tree.diff` 中
- `panel-nt36532-wqhd-dual-dsi-dsc.c`（DCS 序列，见 `Resources/Panel/nt36532-init-sequence.md`）

## 1. 地址与寄存器块

| 块 | 基址 | 长度 | 备注 |
|---|---|---|---|
| MDSS 顶层 | `0x0AE00000` | 0x1000 | dispcc 之外的顶层控制 |
| DSI0 控制器 | `0x0AE94000` | 0x400 | 视频/命令引擎 |
| DSI0 PHY | `0x0AE95000` | 0x200 | `dsi_phy` |
| DSI0 PHY lane | `0x0AE95200` | 0x280 | `dsi_phy_lane` |
| DSI0 PLL | `0x0AE95500` | 0x400 | `dsi_pll` |
| DSI1 控制器 | `0x0AE96000` | 0x400 | |
| DSI1 PHY | `0x0AE97000` | 0x200 | |
| DSI1 PHY lane | `0x0AE97200` | 0x280 | |
| DSI1 PLL | `0x0AE97500` | 0x400 | |

PHY 驱动按 `0x0AE95000`/`0x0AE97000` 起始、`0x2000` 长度整体映射，
所以补丁里的偏移（如 `0x8f4`）会落在 lane / PLL 子块内。

## 2. ABL/厂商留在 DSI 控制器的状态（实测快照后被主线的 fixup 复刻）

`dsi_host.c` 补丁的 `tb710fu_ctrl_fixup()` 每轮写入：

| 偏移 | 值 | 说明 |
|---|---|---|
| `REG_DSI_CTRL` | `0x000001F7` | 控制器使能位组合，ABL 实测值 |
| `0x03C` | `0x06100009` | |
| `REG_DSI_CMD_CFG1` | `0x00013C2C` | |
| `0x080` | `0x80000004` | |
| `REG_DSI_HS_TIMER_CTRL` | `0x0004EA60` | HS 定时器 |
| `REG_DSI_TIMEOUT_STATUS` | `0x00000000` | 清超时 |
| `REG_DSI_CLKOUT_TIMING_CTRL` | `0x00000000` | |
| `0x114` | `0x00001C00` | |
| `0x1B4` | `0x00110006` | |
| `0x1C8` | `0x00000007` | |
| `0x32C` | `0x33531000` | |
| `0x158` | `0x00000000` | |

意义：UEFI 自初始化如果要复用 ABL 的显示链路，至少应让控制器回到这组值，
否则主线的“计算值”会让面板收不到 HS。

## 3. DSI PHY 厂商模拟寄存器（必须照写）

`dsi_phy.c` 补丁在 `msm_dsi_phy_enable()` 末尾按 PHY 基址写下列表，
注释明确：主线的 PHY 配置无法点亮，这组 ABL 值可以。

### DSI0（基址 0x0AE95000）

```
0x0F4=0x3D  0x138=0x96  0x528=0xC0  0x5AC=0x3F  0x5E4=0x0C
0x698=0x00  0x6B8=0x2A  0x6BC=0x56  0x6C0=0x96  0x6C4=0x00
0x6C8=0x00  0x6F4=0xAF  0x6F8=0x02  0x718=0x2A  0x730=0x11
0x748=0x20  0x774=0x00  0x77C=0x76  0x8F4=0x3D  0x938=0x96
0x93C=0x0B  0x944=0x58
```

### DSI1（基址 0x0AE97000）

```
0x03C=0x00  0x0F4=0x3D  0x138=0x96  0x140=0x19  0x528=0xC0
0x590=0x29  0x594=0x2A  0x5BC=0x10  0x5E0=0x41  0x5E4=0xAB
0x5E8=0x6A  0x660=0x0C  0x670=0x54  0x6B0=0x22  0x6B4=0x00
0x6B8=0x00  0x6BC=0x00  0x6C0=0x00  0x6C4=0x00  0x6C8=0x00
0x6CC=0x01  0x6F4=0x00  0x6F8=0x00  0x718=0x82  0x740=0x00
0x748=0x40  0x758=0x03  0x77C=0x00  0x83C=0x00  0x8F4=0x3D
0x938=0x96  0x940=0x19
```

## 4. PHY 时序（厂商数组，覆盖计算值）

```
clk_zero   = 0x27
clk_prepare= 0x0A
clk_trail  = 0x0A
hs_exit    = 0x1B
hs_zero    = 0x19
hs_prepare = 0x0A
hs_trail   = 0x0B
hs_rqst    = 0x0A
clk_pre     = 0x20
clk_post    = 0x0F
```

补丁特别注明：驱动硬编码的 T9=0x02、T10=0x04、T11=0x00 与厂商数组一致，
可作为“映射正确”的交叉验证。

## 5. PHY rescode 修正

`dsi_phy_7nm.c` 补丁把 `glbl_rescode_top_ctrl` 从 `0x3C` 改成 `0x3D`
（<1500 MHz 分支），`bot_ctrl` 保持 `0x38`；≥1500 MHz 分支 top 改 `0x01`、
bot `0x3C`。理由：SM8650 的 DPHY 在 PHY 上电前必须让 HS 摆幅校准使用正确参考。

## 6. 链路与面板参数（来自 DTS/驱动）

- 双 DSI，每路 4 lane，RGB888，DSC v1.1
- 分辨率 3200×2000@120 Hz，Htotal 3524 / Vtotal 2260
- DSC：slice 800×20，2 slice，8 bpc，bpp `8<<4`，block_pred 1
- 复位 GPIO TLMM 133；偏压 AW37504（i2c6 0x3E）；背光 SY7758（i2c6 0x2E）
- PHY 时钟：`dispcc DISP_CC_MDSS_AHB_CLK` + `rpmhcc RPMH_CXO_CLK`
- DSI 控制器时钟需在 dispcc 侧配置（UEFI 若能用 `EFI_CLOCK_PROTOCOL`
  按名字取 ID，可优先尝试 `mdss_dsi0_ahb_clk` 一类名称）

## 7. 自初始化最小顺序（建议）

1. I2C6 就绪（已完成），读 SY7758 ID / AW37504 寄存器确认供电。
2. 解开面板复位（TLMM 133），按驱动要求的双脉冲（10 ms 两组）。
3. 使能 DSI0/1 的 AHB 与 PLL 参考时钟；确认 dispcc 输出。
4. 写 PHY 固定表（第 3 节），再配 PLL（按 `dsi_phy_7nm.c` 的分频/PostDiv）。
5. 配 DSI 控制器为命令模式，写第 2 节快照值。
6. 通过 DSI 发 DCS：`Resources/Panel/nt36532-init-sequence.md` 全序列。
7. 切回视频模式，配 3524×2260 时序与 DSC PPS，开启双路同步。
8. 点亮背光（SY7758 0x10/0x11），再交给 GOP。

## 8. 未解决 / 需实机确认

- dispcc 时钟在 UEFI 下是否已被 ABL 打开；若没有，需要 clock 协议或直接写
  dispcc 寄存器（基址待从 `sm8650.dtsi` 取）。
- 面板 vddio/vci/vdd/avdd 的 regulator 归属（PMIC GPIO 还是外部 LDO）。
- 双 DSI 同步主从关系（DTS 的 `qcom,dsi-display-active` 与 split link 配置）。
- DCS 命令模式下 ACK/超时行为需按第 2 节快照校准。
