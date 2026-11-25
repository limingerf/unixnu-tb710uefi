# 代码审查报告（多轮）

范围：`unixnu-tb710uefi`（主）、`Android/ksu-module`、`Scripts`，并对 `UniXNU-tb710fu` /
`adnroid_device_TB710FU_recovery` 做了交叉一致性检查。

方法：静态模式扫描（丢弃返回值、内存操作、越界）→ 关键路径逐行读（GPT/UFS/I2C/菜单/模块）
→ 寄存器级对照主线 DTS 与 Linux 驱动。**所有结论都基于源码，未做实机验证。**

严重度：P0 = 可能丢数据/破坏镜像；P1 = 功能失效或高风险；P2 = 维护性/一致性问题。

> 修复进度（2026-11-25）：P0-1/2/3 已修复并编译通过（UFS cache 维护 + 4KiB PRDT 分段 + IoAlign=4；GPT 固定 512 字节 LBA，非 512 块设备走整块读改写）；P1 的 Display 帧缓冲按 stride 计算、菜单切槽按 boot 分区内容判定固件槽已修复。I2C TLMM、电池寄存器、CDC 复位、死代码清理仍待处理。

---

## P0

### UFS-1 缺少 DMA 缓存维护（`Drivers/Tb710fuUfsDxe/Tb710fuUfsDxe.c`）

`UfsScsiCommand()` 直接把缓冲区地址写进 PRDT，然后敲门铃。全仓库搜不到
`CacheFlushDataRange` / `WriteBackInvalidateDataCacheRange` / `InvalidateDataCacheRange` 调用。

ARM 上 EDK2 通常开着 MMU 和 D-cache：写操作前未 clean，UFS 可能读到旧数据；读完成后未
invalidate，CPU 可能读到旧 cache line。表现为文件系统“写成功但内容不对/读回校验随机失败”。

**修法**：写路径 `WriteBackInvalidateDataCacheRange(Buffer, Length)`；读路径完成后再
`InvalidateDataCacheRange`；并在完成轮询后加 `MemoryFence()` 再读 `Trd->Ocs`。

### UFS-2 单条 PRDT 假设缓冲区物理连续

`PrdtL = 1`、`DbCount = Length - 1`，整段 64 KiB 用一条 PRDT 描述。`AllocatePool` 的 64 KiB
不保证物理连续；DiskIo 传下来的缓冲区也可能跨页不连续。一旦不连续，DMA 会写到错误的物理页。

**修法**：按 4 KiB 页切分 PRDT（最多 16 条），逐页填 `DbAddr`；或强制用
`AllocateAlignedPages` 的 bounce buffer 并保证连续。

### GPT-1 GPT 的 LBA 单位被当成 `Media->BlockSize`

`Tb710fuBootSlotLib.c` 全部用 `MultU64x32(Lba, BlockIo->Media->BlockSize)` 换算字节偏移
（第 152/226/438/450/465/480 行）。GPT 规范里 LBA 固定 512 字节；若 BlockIo 报告
`BlockSize == 4096`（我们自己的 UFS 驱动就会报 4K），所有 GPT 读写会偏 8 倍，直接写坏分区表。

**修法**：进入前断言 `Media->BlockSize == 512`，否则改用 `DiskIo` 的 512 字节视图或自己做
`Lba * 512` 换算。

---

## P1

### UFS-3 `Media.IoAlign = 0`，但 PRDT 需要字对齐

`mUfs->Media.IoAlign = 0` 等于告诉上层“任意对齐都可以”。UFS HCI 的 PRDT 数据缓冲区要求
至少 4 字节对齐，非对齐指针会让控制器行为未定义。建议 `IoAlign = 4`（或按控制器要求设 8）。

### DISP-1 `FrameBufferSize` 没有按 stride 计算（潜伏）

`Tb710fuDisplayDxe.c:207/253` 用 `Width * Height * 4` 作为帧缓冲大小，但
`PixelsPerScanLine` 用的是 `PcdPanelStridePixels`。当前 PCD 恰好等于 3200，所以暂时无害；
一旦面板 stride 与宽度不一致（例如 DSC 双 DSI 拼接），GOP 会少报缓冲区，Blt 按 pitch 写就越界。
**修法**：`FrameBufferSize = Stride * Height * 4`，并用它做 `Region.Length` 校验。

### I2C-1 没有配置 TLMM（GPIO 56/57 → qup1_se6）

`Tb710fuI2cLib` 只配 GENI 内部寄存器，不碰引脚复用。若 ABL/安卓没把 GPIO56/57 设成
`qup1_se6`，I2C6 完全无波形，表现为 `Tb710fuPanelPower: 未识别`。
**修法**：在 `Tb710fuI2cInitialize` 里补 TLMM 配置（参照 `Tb710fuSpiLib` 的时间参数写法），
或明确要求“仅在上层已配置时调用”。

### I2C-2 TX FIFO 未检查可用空间

`Tb710fuI2cWrite()` 读了 `SE_GENI_TX_FIFO_STATUS` 但结果丢弃，直接连写。当前只写 2 字节
（寄存器+值）没问题，但 `MAX_XFER_BYTES = 16` 已允许更长写；一旦有人用长写就会 FIFO 溢出。
**修法**：循环里等 `TX_FIFO_STATUS` 的 not-full 位；或把上限降到 FIFO 深度。

### MENU-1 `DoSlotSwitch()` 用“另一槽”，固件在 A 槽时会自循环

`Target = (Active == A) ? B : A`。正常部署固件在 B、安卓在 A，没问题；但如果哪天把固件也刷进
A（或 ABL 回退到 A 启动），菜单点“启动安卓”会把槽切到 B（还是固件），重启后又回到菜单。
**修法**：显式认定“安卓槽 = A”，切之前校验目标槽是安卓 boot 镜像（`ANDROID!` 头），否则报错。

### MOD-1 安卓从 b 槽启动时映射会乒乓

`service.sh` 用 `ro.boot.slot_suffix` 反推目标：`_b → TARGET=0`（切到 a）。若安卓本身跑在 b
（例如刷了双份或回退），脚本会把槽切到 a —— 而 a 里可能也是安卓，形成“UEFI→安卓→UEFI”抖动。
**修法**：固定“UEFI 槽 = b、安卓槽 = a”，并校验当前槽必须是 a 才动作。

### BAT-1 充电器寄存器偏移与量程仍是推断

`Tb710fuBatteryDxe.c` 读 `PeripheralBase + 0xA0` 当 VBAT，按 12 位 / 6V 满量程换算。
主线把电池交给 `pmic-glink`（ADSP），没有可直接对照的 SPMI 偏移；现在 SID 已按 DTS 改成 7，
但 **0xA0 与 6V 量程没有任何证据**。好在有 2.5–5.2 V 合理性检查，读歪会显示“不可用”，
不会伪造电量。建议后续用真机 SPMI 扫描确认偏移。

---

## P2

| 编号 | 位置 | 问题 |
|---|---|---|
| GPT-2 | `CommitGpt()` | 写头用 `sizeof(EFI_PARTITION_TABLE_HEADER)` 而不是 `Header.HeaderSize`；若遇到 HeaderSize > 92 的 GPT 会写错。写完也没有回读校验。 |
| GPT-3 | `Tb710fuBootSlotLib.c` | 一次性切槽（`TBSLOT1/TBSLOT2`、`ONESHOT_FILE`）已废弃但代码仍在，和现行闭环设计混淆。 |
| BAT-2 | `Tb710fuBatteryDxe.c:15` | 注释仍写“默认 SID 2”，与实际 PCD（7）不一致（本次已修）。 |
| MOD-2 | `service.sh:53` | `MZ` 校验过宽：任何 PE 镜像都能过，真正的身份校验只剩 `_FVH`/标记串。 |
| MOD-3 | `action.sh` | 与 `service.sh` 重复实现切槽与校验，两份逻辑容易漂移，建议抽公共 `lib.sh`。 |
| BUILD-1 | `Scripts/build.sh` | 目标软链若已存在但悬空，`ln -s` 失败会让 `set -e` 直接退出；也没检查 `Binaries/tb710fu` 是否存在。 |
| CDC-1 | `SerialReset()` | 直接返回成功，没有清端点/重置 CDC 状态，`Reset()` 语义不完整。 |
| REC-1 | `adnroid_device_TB710FU_recovery/BoardConfig.mk` | 只定义了 `BOARD_RECOVERYIMAGE_PARTITION_SIZE`，没有 `BOARD_BOOTIMAGE_PARTITION_SIZE`；构建脚本按默认值处理时可能给出错误的 boot 镜像尺寸上限。 |

---

## 已核对、暂未发现问题的部分

- **按键环形队列**：`(head+1)%depth == tail` 判满、`tail==head` 判空，读写指针推进正确。
- **CDC 描述符**：`#pragma pack(1)` 全程有效，67 字节布局与 `wTotalLength = sizeof(struct)` 一致。
- **显示**：`FrameBufferSize > Region.Length` 与 `LooksMapped()` 两道校验都在，越界会拒绝发布 GOP。
- **GPT CRC**：头 CRC 计算前把 `CRC32` 清零、分区项数组 CRC 单独重算，公式正确。
- **槽位写入**：先读主/备头并校验 CRC，任一损坏就中止；切换只动 `Attributes` 的 bit0。

---

## 交叉仓库检查

- `UniXNU-tb710fu`：文档与脚本未发现与本仓库冲突的分区假设；`docs/TWRP_BOOT_PLAN.md` 的
  boot 链字段与我们实测一致。
- `adnroid_device_TB710FU_recovery`：`BOARD_SUPER_PARTITION_SIZE`、
  `BOARD_RECOVERYIMAGE_PARTITION_SIZE` 与实测一致；缺 boot 尺寸定义（见 REC-1）。

---

## 建议修复顺序

1. UFS-1 / UFS-2（缓存 + PRDT 分页）——直接关系到读写正确性
2. GPT-1（512 字节 LBA 断言）——写坏 GPT 的代价最高
3. I2C-1（TLMM 配置）——决定面板电源驱动是否真的能通信
4. MENU-1 / MOD-1（槽位方向固定为“UEFI=b、安卓=a”）
5. 其余 P2 随手清理
