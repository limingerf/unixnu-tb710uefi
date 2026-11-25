# unixnu-tb710uefi

联想 **TB710FU**（小新 Pad Pro GT，SM8650Q-AB / pineapple / topaz）的 **UEFI 固件**，基于
[Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) 的 EDK2 基座构建，
与 [limingerf/UniXNU-tb710fu](https://github.com/limingerf/UniXNU-tb710fu)、
[morannlx/android_device_TB710FU_recovery](https://github.com/morannlx/adnroid_device_TB710FU_recovery) 配套。

本仓库只做一件事：**在本机已有的 ABL 点亮结果上，提供一个中文 UEFI 菜单，并支持在 UEFI 与安卓之间自由切换**。

## 现状

| 项目 | 状态 |
|---|---|
| 全平台编译（CLANGPDB / AARCH64 / DEBUG） | ✅ 已产出 `Artifacts/SILICIUM_UEFI.fd`（3,145,728 字节，0xA7100000） |
| 中文界面（自绘点阵字库 241 字形 / 两档字号） | ✅ 已编入 |
| 显示（复用 ABL 扫描输出发布 GOP，3200x2000 / 32bpp） | ✅ 已编入 |
| 电池 / 充电（PM8550B SPMI 只读，fail-closed） | ✅ 已编入；SID=7 来自主线 DTS，外设基址仍为推断 |
| 触控（NT36532 轮询） | ✅ 已编入 |
| 面板电源 / 背光（i2c6：AW37504 + SY7758 探测、亮度写） | ✅ 已编入，仅供阅读与调亮度；偏压寄存器不写 |
| 按键（SPMI 采样 + SimpleTextIn/InputEx） | ✅ 已编入 |
| UFS（自写 UFSHCI + BlockIo，含写后回读校验） | ✅ 已编入 |
| USB CDC-ACM 串口（VID 0x2717 / PID 0x710F） | ✅ 已编入 |
| 双系统切换（GPT SLOT_ACTIVE 位 + 安卓侧模块闭环） | ✅ 固件与模块两侧代码完成，**未实机验证** |

> 说明：以上“已编入”指代码进入最终 FD 并通过编译链接，**没有在真机上跑过**。
> 首次上机请从 EDL（9008）备份开始，详见“风险”。

## 目录

```
Platform/Lenovo/tb710fuPkg/     包本体（DSC/FDF/DEC、驱动、菜单、字体）
  Drivers/                      Display / Touch / KeyInput / Battery / Ufs / Cdc / Slot
  Library/                      Pmic / BootSlot / Spi / MemoryMap / ConfigurationMap
  Applications/Tb710fuMenu/     中文菜单（自绘 UI）
Android/ksu-module/             安卓侧 KernelSU/Magisk 模块：开机把活动槽指回本固件
Artifacts/                      产出物（FD + SHA-256）
Scripts/                        构建与字体生成
```

## 构建

```bash
# 依赖：Mu-Silicium 源码树 + LLVM 17（clang / lld-link / llvm-lib）
MU_ROOT=/path/to/Mu-Silicium LLVM_BIN=/path/to/llvm/bin ./Scripts/build.sh
```

脚本会自动把本仓库的包软链到 `Mu-Silicium/Platforms/Lenovo/tb710fuPkg`，
构建参数为：

```
-p tb710fuPkg/tb710fu.dsc -a AARCH64 -t CLANGPDB -b DEBUG
-D TB710FU_BINARIES=TRUE -D FD_BASE=0xA7100000 -D FD_SIZE=0x300000 -D FD_BLOCKS=0x300
-D ENABLE_SECUREBOOT=0 -D DEVICE_MODEL=0 -D MEMORY_PROTECTION=TRUE -D SHIP_MODE=FALSE
```

产物：`Build/tb710fuPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd`，脚本同时复制到 `Artifacts/` 并写 SHA-256。

字库由 `Scripts/gen_chinese_font.py` 从 NotoSansCJK 生成，产物已提交（`Include/Tb710fuFont.h`，688 KB），
正常构建不需要再跑。

## 双系统怎么工作

本机 **没有** `bootloader_control`（`misc` 里只有 `bootonce-bootloader`），`fastboot boot` 也不可用，
槽位只体现在 GPT 分区项的 `SLOT_ACTIVE` 位。所以采用“**菜单常驻 + 模块回票**”的闭环：

```
安卓开机完成 ──(KernelSU 模块：set-active = UEFI 槽)──▶ 重启
                                                        │
                                                        ▼
                                             UEFI 菜单（本固件）
                                                        │
                                        选“启动安卓”→ set-active = 安卓槽 + 复位
                                                        │
                                                        ▼
                                                    安卓启动 …（循环）
```

- 两个方向都是**普通的一次性永久切槽**，不依赖 ABL 的 retry/successful 语义；
- 安卓正常重启、崩溃重启、断电重启，都会回到 UEFI 菜单；
- UEFI 菜单里另有一项“槽位与固件信息”，只读不改写。

模块在切换前会校验目标槽确实是本固件（`_FVH` / `MZ` / 标记串三选一），
失败就保持原状并写日志 `/data/local/tmp/unixnu_slotarm.log`；
开关文件 `/data/adb/unixnu_dualboot/disabled` 存在时完全不动作。

模块需要 `bootctl` 二进制（从 TWRP ramdisk 取，不入库），打包见 `Android/ksu-module/build.sh`。

## 刷入

FD 走 `boot_b`（当前 UEFI 槽）：

```bash
fastboot flash boot_b Artifacts/SILICIUM_UEFI.fd
fastboot --set-active=b
```

> 刷之前务必确认 `boot_a` 里的安卓内核完好（`fastboot getvar current-slot` 与 GPT 属性都看一眼）。
> `boot_b` 被写成固件后，**只有通过 UEFI 菜单才能回到安卓**，这就是模块存在的意义。

## 风险与已知限制

- **未实机验证**：所有驱动只经过编译，未在 TB710FU 上跑过；首次上机建议先确认 EDL 可用。
- **显示**：不自初始化面板（NT36532 双 DSI + DSC），依赖 ABL 已点亮；读回异常时拒绝发布 GOP。
  主线 DTS 已确认面板挂在 `mdss_dsi0/dsi1`（dual-DSI、sync），reset 为 TLMM 133，
  偏压 AW37504 在 i2c6@0x3e（TLMM 90/91），背光 SY7758 在 i2c6@0x2e；
  但 DSC 初始化序列未上游，故 UEFI 侧暂不自初始化。
  主线驱动里的完整初始化序列、DSC 参数与时序已抽取到 `Resources/Panel/nt36532-init-sequence.md`
  和 `Include/Tb710fuPanel.h`；要真正自初始化还缺 DSI 控制器/DSC 打包/AW37504+SY7758 三块。
- **充电器块**：充电 PMIC 是 **PM8550B（SPMI SID 7，来自 `pm8550b.dtsi` 的 `pmic@7`）**；
  外设基址 0x1000 与寄存器偏移仍是 Qualcomm 充电块惯例，无逐板证据。
  主线把电池/充电交给 `pmic-glink`（ADSP QMI），UEFI 预启动阶段拿不到这条通道，
  因此只能读 SPMI 充电器寄存器；读不到就显示“不可用”，不编造数值。
- **写 GPT**：`PcdUfsAllowWrite` 默认允许写，切槽依赖它；如只想读，可改 PCD 后重编。
- **recovery**：本机 ABL 强制复用 boot 槽内核，TWRP 在 b 槽起不来，故不走 recovery 方案。

## 与 Linux 主线对照

硬件事实以 [SpendyYT/tb710fu-linux](https://github.com/SpendyYT/tb710fu-linux)
（SM8650 主线树，设备树 `sm8650-lenovo-tb710fu.dts`）为准，状态表见
[SpendyYT/tb710fu-mainline](https://github.com/SpendyYT/tb710fu-mainline)。

| 部件 | 主线结论 | 本固件做法 |
|---|---|---|
| 面板 | `lenovo,nt36532-wqhd`，`mdss_dsi0+dsi1` 双 DSI sync，reset TLMM 133 | 复用 ABL 点亮，只发布 GOP |
| 背光 / 偏压 | SY7758 `i2c6@0x2e`；AW37504 `i2c6@0x3e`，TLMM 90/91 | 不碰，沿用 ABL 设置 |
| 触控 | `novatek,NVT-ts-spi` 走 **SPI4 @0x00A90000**，IRQ TLMM 162，9.6 MHz | 与 DTS 一致（轮询模式） |
| 按键 | Volume Up = PM8550 GPIO6（SID 1）；Volume Down = PMK8550 PON resin | 与 DTS 一致 |
| 充电 / 电池 | 充电 PMIC 为 **PM8550B（SID 7）**；电池经 `pmic-glink` 由 ADSP 提供 | SPMI 只读充电器块，SID 已按 DTS 修正为 7 |
| UFS / USB | UFSHCI 0x01D84000，DWC3 0x0A600000 | 自写 UFS BlockIo + CDC-ACM |
| 键盘 / 手写笔 / 传感器 / 摄像头 | 主线也标 ❌ | 不在 UEFI 范围 |

## 参考

- Mu-Silicium（EDK2 基座）：https://github.com/Project-Silicium/Mu-Silicium
- UniXNU-tb710fu（同机型 Linux/UEFI 移植记录）：https://github.com/limingerf/UniXNU-tb710fu
- TB710FU recovery 设备树：https://github.com/morannlx/adnroid_device_TB710FU_recovery
- **Linux 主线树（硬件事实来源）**：https://github.com/SpendyYT/tb710fu-linux
- **主线功能状态**：https://github.com/SpendyYT/tb710fu-mainline
- **主线固件包（panel/touch 固件等）**：https://github.com/SpendyYT/linux-firmware-tb710fu
- **pmOS 设备包**：https://github.com/SpendyYT/device-lenovo-tb710fu
- 双系统机制参考（dizi 实测）：`vildangil/UniXNU-Dizi-Ruan` 的 `dualboot/ksu-module`

## 许可

- 本仓库新增代码：BSD-2-Clause-Patent（与 EDK2 一致）
- 引用的 Mu-Silicium / EDK2 组件遵循其原始许可

## 菜单

UEFI 只提供菜单能力：默认不显示，按住音量键或配置 `[boot] timeout != 0` 才出现；菜单项从 `\EFI\UniXNU\unixnu.toml` 读取。见 `docs/MENU_CONFIG.md`。

## 启动目标

菜单与 CDC 串口均可进入 A 槽 fastbootd、引导器 fastboot、A 槽 recovery、EDL 9008；机制与待验证项见 `docs/BOOT_TARGETS.md`。
