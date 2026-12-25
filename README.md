# unixnu-tb710uefi

联想 **TB710FU**（小新 Pad Pro GT，SM8650Q-AB / pineapple / topaz）的 **UEFI 固件**，基于
[Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) 的 EDK2 基座构建，
与 [limingerf/UniXNU-tb710fu](https://github.com/limingerf/UniXNU-tb710fu)、
[morannlx/android_device_TB710FU_recovery](https://github.com/morannlx/adnroid_device_TB710FU_recovery) 配套。

本仓库只做一件事：**在本机已有的 ABL 点亮结果上，提供一个中文 UEFI 菜单，并支持在 UEFI 与安卓之间自由切换**。

## 现状

| 项目 | 状态 |
|---|---|
| 全平台编译（CLANGPDB / AARCH64 / DEBUG） | ✅ 已产出 `Artifacts/SILICIUM_UEFI.fd`（3,145,728 字节，`0xA7100000`，SHA-256 `949bc7ac...`；DarwinBoot 已按 32 MiB 对齐内核加载基址，支持 16 KiB 页内核） |
| 现代多系统中文界面（4bpp 抗锯齿字库 + 离屏缓冲 + 2×3 圆角卡片网格与双页工具箱） | ✅ 已重构并完成宿主机 3200×2000 渲染验证（零闪烁局部重绘，支持触控与物理键） |
| 显示（复用 ABL 扫描输出发布 GOP，3200x2000 / 32bpp） | ✅ **已实机验证**（已补完整 GCD 区间校验） |
| 电池 / 电量（PMK8550 `SID 0 @ 0x9000` ADC5 Gen3 -> PM8550B `SID 7`） | ✅ **已实机验证**（`ch 0x94/0x8F` 实测 `4424 mV` / `100%`，与 `pmic-glink` 一致） |
| 触控（NT36532 轮询，TLMM GPIO Bit-Bang SPI4 + 内置 FV 固件兜底） | ✅ **已内置 `novatek_nt36532_fw.bin`**（MD5 `bca72e403b2b4a521127dcc84fc9848f`，优先读卷上覆盖，缺失时自动从 UEFI FV 加载） |
| 面板电源 / 背光（i2c6：AW37504 + SY7758 探测） | ✅ **已实机验证**（`backlight=1 id=0x63 bias=1 voutp=0x12 voutn=0x12`） |
| 按键（SPMI 采样 + SimpleTextIn/InputEx） | ✅ **已实机验证**（音量键上下、电源键确认） |
| UFS LUN 4 与 A/B 槽位识别（自写 UFSHCI + SMMU `SID 0x60` 直通 + `WLUN 0xD0` 唤醒） | ✅ **已实机验证**（实测 `slot active=1 count=2 ab_parts=14 boot_lun=2`，主/备 GPT CRC 校验与 UFS `bBootLunEn` 切换） |
| USB CDC-ACM 串口（`VID 0x1209 / PID 0x0001`，`TB710FUUEFI001`） | ✅ **已实机验证**（双向交互、命令自动暂停倒计时、`ExitBootServices` 干净交接给 macOS `TB710FUCDC001`） |
| 一键进入 EDL 9008（内联 QCOM SCM `0x01FD9000` bit 0 + `PSCI SYSTEM_RESET2`） | ✅ **已实机验证**（菜单触控与串口 `edl` 命令均实测直进 9008） |
| 双系统切换与重设槽位（Qualcomm `0x3F`/`0x3A`/`0x04`/`0x00` + TypeGUID 互换 + `bBootLunEn` + 清 BCB） | ✅ **已实机验证**（菜单「启动安卓」「重设 A/B 槽位」与串口 `resetslot` 均已实测通过） |

> 说明：以上标为“**已实机验证**”的功能均已在 **TB710FU（SM8650Q-AB，`boot_b`）** 真机上完成端到端实测。
> 首次刷机前仍建议确认 EDL（9008）可用并做好分区备份，详见“风险与已知限制”。

## 目录

```
Platform/Lenovo/tb710fuPkg/     包本体（DSC/FDF/DEC、驱动、菜单、字体、触控固件）
  Drivers/                      Display / Touch / KeyInput / Battery / Ufs / Cdc / Slot
  Firmware/                     内置 Novatek NT36532 触控固件（novatek_nt36532_fw.bin）
  Library/                      Pmic / BootSlot / Spi / MemoryMap / ConfigurationMap
  Applications/Tb710fuMenu/     现代 2x3 卡片中文菜单（自绘抗锯齿 UI）
Android/ksu-module/             安卓侧 KernelSU/Magisk 模块：开机把活动槽指回本固件
Artifacts/                      产出物（FD + SHA-256）
Scripts/                        构建与字体生成
```

## 构建

```bash
# 依赖：Mu-Silicium 源码树（含 DarwinBootPkg）+ LLVM 17（clang / lld-link / llvm-lib）
MU_ROOT=/path/to/Mu-Silicium LLVM_BIN=/path/to/llvm/bin ./Scripts/build.sh
```

脚本将本仓库的包链接到 `Mu-Silicium/Platforms/Lenovo/tb710fuPkg`。如果已有其他平台包占用该路径，脚本会停止。默认构建参数如下。

```
-p tb710fuPkg/tb710fu.dsc -a AARCH64 -t CLANGPDB -b DEBUG
-D TB710FU_RAM_GIB=8 -D TB710FU_ENABLE_UFS=0 -D FD_BASE=0xA7100000 -D FD_SIZE=0x300000 -D FD_BLOCKS=0x300
-D ENABLE_SECUREBOOT=0 -D DEVICE_MODEL=0 -D MEMORY_PROTECTION=TRUE -D SHIP_MODE=FALSE
```

默认选择 8 GiB。针对 TB710FU 12 GiB 机型，在已配置的 Mu-Silicium 环境使用 `TB710FU_RAM_GIB=12 ./Scripts/build.sh`。12 GiB 配置依据实机 Android 内存布局与保留区调整：`RAM_Mid0` 缩短至 761 MiB（`0x2F900000`，-2 MiB），`RAM_Mid1` 缩短至 127 MiB（`0x07F00000`，-32 MiB），`RAM_High` 从 5120 MiB 扩展至 8950 MiB（`0x22F600000`，+3830 MiB，结束地址由 `0xA00000000` 扩展至 2 MiB 对齐的 `0xAEF600000`），其余 45 项区域保持不变。XNU 实际可用内存还取决于引导器交接的内存表。该 12 GiB 固件已在 TB710FU 12 GB 样机（P15–P24 阶段）实机启动运行；不同设备的内存保留区以及 SM8650Q-AB 单机屏蔽的 CPU 核心存在差异，新设备仍需先核对本机内存表与在线核心（MPIDR）后再启动。

脚本检查 `Build/tb710fuPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd` 实际内存表与所选配置一致后，才复制 FD 并写 SHA-256。8 GiB 产物保存在 `Artifacts/`，12 GiB 保存在 `Artifacts/12gb/`。同一 Mu 工作区应串行构建两档。

> **16 KiB 页内核**：`$MU_ROOT/DarwinBootPkg` 需使用 [UniXNU/DarwinBoot](https://github.com/UniXNU/DarwinBoot) `65b337aa` 或更新版本（`BLOCK_SIZE = SIZE_32MB`），把内核物理加载基址按 32 MiB L2 block 对齐；旧版 2 MiB 对齐在引导启用 `XNU_ARM64_16K_PAGES=1` 的内核时会于 UEFI 交接后黑屏。仓库内 `Artifacts/SILICIUM_UEFI.fd` 已包含该修复；重建 12 GiB 固件前也请同步更新 `DarwinBootPkg`。

字库由 `Scripts/gen_chinese_font.py` 生成 4bpp（16 级灰度）抗锯齿点阵（支持 Linux Noto Sans CJK 与 Windows 微软雅黑），产物已提交（`Include/Tb710fuFont.h`），正常构建不需要再跑。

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

- **实机验证范围**：单中文 UEFI 菜单、GOP 3200x2000 显示、NT36532 触控、SPMI 按键、USB CDC-ACM 串口（`help`/`diag`/`slot`/`edl` 及 `ExitBootServices` 交接）、UFS LUN 4 唤醒与 A/B 槽位解析（`slot active=1 count=2 ab_parts=14`）、内联 SCM 进 EDL 9008 均已真机验证；首次上机仍建议先确认 EDL 可用并备份关键分区。
- **UFS 硬件细节**：ABL 交接给 UEFI 前会将 UFS 置入低功耗 Sleep 状态（直接发 `TEST UNIT READY` 会返回 Sense `02/04/02`），本驱动在初始化阶段会先配置 Apps SMMU（`SID 0x60` 直通），并向 Well-Known LUN `0xD0` 发送 SCSI `START STOP UNIT`（`PC=1 ACTIVE`）唤醒设备后再枚举 LUN 4；A/B 槽位标志遵循 Qualcomm GPT byte 6 `bit 50`（`0x04ULL << 48`）与非活动槽 `PartitionTypeGUID` 交换规范。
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
