# NT36532 WQHD 双 DSI 面板：主线初始化资料

来源：`SpendyYT/tb710fu-linux` 的
`drivers/gpu/drm/panel/panel-nt36532-wqhd-dual-dsi-dsc.c`（`compatible = "lenovo,nt36532-wqhd"`）。
本目录把它整理成 UEFI 侧可用的形式，**目前固件仍未使用**——显示依旧复用 ABL 点亮结果。

## 面板基本参数

| 项 | 值 |
|---|---|
| 分辨率 | 3200 × 2000 |
| 刷新率 | 120 Hz |
| 物理尺寸 | 185 mm × 150 mm |
| 接口 | 双 DSI（dsi0 + dsi1，`qcom,sync-dual-dsi`），每路 4 lane |
| 像素格式 | RGB888（8 bpc） |
| 连接方式 | `MIPI_DSI_MODE_VIDEO \| CLOCK_NON_CONTINUOUS \| MODE_LPM` |
| 供电 | vddio / vci / vdd / avdd（AW37504 提供 avdd 5.8 V） |
| 复位 | TLMM 133，低有效 |

## 时序（120 Hz，单位：像素/行）

| 参数 | 值 |
|---|---|
| hdisplay / hsync_start / hsync_end / htotal | 3200 / 3476 / 3492 / 3524 |
| vdisplay / vsync_start / vsync_end / vtotal | 2000 / 2026 / 2028 / 2260 |
| pixel clock（按驱动公式） | (3524 × 2260 × 120) / 1000 ≈ 955.7 MHz |

## DSC 配置（v1.1）

| 项 | 值 |
|---|---|
| slice | 800 × 20，slice_count = 2 |
| bits_per_component | 8 |
| bits_per_pixel | 8（`8 << 4` 的打包写法） |
| block_pred_enable | true |

PPS（Picture Parameter Set）在 Linux 侧由 `drm_dsc_pps_payload_pack()` 由上述参数生成，
不是固定常量；UEFI 若实现，需要自己按 DSC 规范打包 128 字节并通过 DCS `0x9A` 下发。

## 复位时序

```
RESET 拉高 10 ms → 拉低 10 ms → 拉高 10 ms → 拉低 10 ms
```

（驱动里 `gpiod_set_value(reset, 1/0)` 各两次，中间各 `usleep_range(10000, 11000)`；
面板 reset 为低有效，实际电平以原理图为准。）

## 初始化序列（DSI0 发送，同步双 DSI 会复制到 DSI1）

```text
ff 2a
fb 01
bc 66 06
ff f0
fb 01
fa 05
76 16
ff 27
fb 01
d0 13
d1 54
d2 38
de 40
df 02
ff 23
fb 01
00 80
05 24
07 00
08 01
09 c2
10 00
11 03
12 eb
15 15
16 13
30 ff
31 ff
32 ff
33 fc
34 f9
35 f5
36 f2
37 f0
38 ed
39 eb
3a e8
3b e5
3d e3
3f e0
40 de
41 db
58 ff
59 ff
5a fa
5b f7
5c f2
5d eb
5e e3
5f d9
60 d1
61 cc
62 c7
63 bf
64 ba
65 b5
66 b0
67 ab
19 00
1a 02
1b 04
1c 08
1d 0e
1e 14
1f 18
20 1e
21 22
22 26
23 2a
24 30
25 34
26 38
27 3c
28 3f
29 10
2b 28
ff 25
fb 01
c0 0c
ff 24
fb 01
98 80
ff 10
fb 01
51 0f ff      # 亮度（PWM 使能）
53 24
55 01
3b 03 ea 1a 04 04 00
90 03         # DSC enable
<PPS 128 字节>  # DCS 0x9A，由 DSC 参数生成
9d 01
b2 91
b3 40
05            # DCS exit sleep，随后 120 ms
29            # DCS display on，随后 20 ms
```

## 与 UEFI 的距离

固件里已经有 `Tb710fuPanel.h`（同一份序列的结构化数组），但还缺：

1. **DSI 控制器驱动**（DSI0/DSI1 的 PLL、PHY、DMA、video mode 时序）；
2. **DSC 打包**（PPS 生成 + slice 输出）；
3. **AW37504 / SY7758 的 I2C 初始化**（i2c6@0x3e、i2c6@0x2e，TLMM 90/91）。

这三块补齐之前，UEFI 只能沿用 ABL 已经点亮的面板，GOP 画在既有帧缓冲上。
