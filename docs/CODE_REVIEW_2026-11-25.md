# 代码审查报告（第二轮，2026-11-25）

范围：`Platform/Lenovo/tb710fuPkg` 全部自有源码、`Include/*.inc`、`tb710fu.dsc/fdf`、
`Scripts/build.sh`、`Android/ksu-module/*`；重点覆盖最近提交的“配置驱动菜单 / 默认隐藏 /
四个启动目标 / BCB / EDL”。

方法：逐行读关键路径 + 交叉检查 DSC/FDF/APRIORI 的实际装载顺序。

> **状态更新（2026-11-25 晚）**：本报告最初是静态审查；随后已按报告修复代码并重新编译。
> 下面的问题描述保留作为回归清单，标题后的【状态】表示当前工作区代码状态。
> **仍未实机验证**；标为“未彻底”或“未修复”的项目不要当成已完成。

---

## P0（可能丢数据或让目标完全失效）

### P0-1 UFS 命令描述符和 TRD 没有做 cache 维护 【已修复：Desc/TRD 写回，Rsp/TRD 完成后失效，门铃前 MemoryFence。】

`Drivers/Tb710fuUfsDxe/Tb710fuUfsDxe.c:230-263`

`UfsScsiCommand()` 只对数据缓冲区做了
`WriteBackInvalidateDataCacheRange(Buffer, Length)`，但真正被控制器读取的
**命令描述符 `Desc`（含 Command UPIU / PRDT）和 `Trl[Slot]`（UTP_TRD）没有 clean**；
命令完成后也没有对 `RspUpiu`、`Trd->Ocs` 做 invalidate，只加了一个 `MemoryFence()`。

在 ARM UEFI 上 `AllocatePages(EfiBootServicesData)` 是普通 cacheable 内存，而
`MemoryFence` 不会写回 D-cache。后果可能是：

- 控制器读到旧的/未写回的命令描述符，命令直接失败；
- 控制器已经完成，CPU 仍从 cache 读到初始值 `Ocs=0`，把失败命令当成成功；
- 响应 UPIU 的 `Response` / `ResTranCount` 读到旧值。

**这是比数据 buffer 更隐蔽的一类 DMA 一致性问题，且现有 P0 修复没有覆盖。**

修法：填完 `Desc`、`Trl[Slot]` 后分别 `WriteBackInvalidateDataCacheRange()`，
门铃前置 `MemoryFence()`；完成后先 invalidate 响应区（`Desc + 32` 起 56 字节）和
`Trl[Slot]`，再读 `Ocs` / `Response` / `Residual`。

### P0-2 PRDT 按“长度”切 4 KiB，没有按“地址”切页边界 【已修复：PRDT 按 4 KiB 地址边界切分，单条命令限制 60 KiB、最多 16 条。】

`Drivers/Tb710fuUfsDxe/Tb710fuUfsDxe.c:239-247`

```c
UINTN This = MIN (EFI_PAGE_SIZE, Length - Offset);
UINT64 Addr = (UINT64)(UINTN)Buffer + Offset;
```

只保证每条 PRD 的数据长度不超过 4096，没有保证 `Addr` 本身落在 4 KiB 页起点。
若 `Buffer` 不是 4 KiB 对齐（`Media.IoAlign = 4` 只承诺 4 字节对齐，
`AllocatePool` 通常也只有 8 字节对齐），第一条 PRD 就会跨 4 KiB 边界。
UFS HCI 的 PRD 条目不应跨 4 KiB 页；跨页后也可能落到不连续的物理页。

**修法**：

```c
UINTN PageRemain = EFI_PAGE_SIZE - (UINTN)(Addr & (EFI_PAGE_SIZE - 1));
UINTN This = MIN (PageRemain, Length - Offset);
```

或者强制用 4 KiB 对齐的 bounce buffer。

### P0-3 `UfsFlushBlocks()` 是空实现，GPT/BCB 可能在复位时丢失 【已修复：实现 SYNCHRONIZE CACHE(10)，并打开 Media.WriteCaching。】

`Drivers/Tb710fuUfsDxe/Tb710fuUfsDxe.c:532-538`

```c
STATIC EFI_STATUS EFIAPI UfsFlushBlocks (...) { return EFI_SUCCESS; }
```

`Tb710fuSlotSetActive()` 写完 GPT 后依赖 `BlockIo->FlushBlocks()` 落盘，
`Tb710fuBootSlotWriteBcb()` 写完 BCB 也调用它。UFS 设备通常有写缓存，
空实现等于没有发 `SYNCHRONIZE CACHE`；紧接着 `gRT->ResetSystem()` 时，
GPT 属性或 BCB 可能还停留在设备缓存里。

**修法**：实现 SCSI `SYNCHRONIZE CACHE(10)`（CDB `0x35`），至少覆盖刚写的
GPT/BCB 范围；并在 `CommitGpt()` 后回读校验。

### P0-4 实际生效的可能是厂商 `UFSDxe`，自建 UFS 的修复全部被让位 【未彻底：让位条件已收窄到“设备路径确实是 UFS”，但 APRIORI/DXE 仍先加载厂商 UFSDxe；若厂商正常发布 BlockIo，自建驱动仍让位。】

`Drivers/Tb710fuUfsDxe/Tb710fuUfsDxe.c:695-706`

自建驱动发现任意已有 `BlockSize=4096`、`LastBlock>0x100000` 的 BlockIo 就
`return EFI_SUCCESS` 让位。而 `Include/APRIORI.inc:48` 在自建驱动之前装载了
`Binaries/tb710fu/QcomPkg/Drivers/UFSDxe/UFSDxe.inf`，`Include/DXE.inc:43-48`
也同时包含两者。

这意味着：**如果厂商 UFSDxe 正常发布块设备，P0-1/2/3 所在的自建 UFS 代码根本不会执行**，
之前提交的 UFS cache/PRDT 修复在成品 FD 里可能是死代码。必须先确认实际提供
`BlockIo` 的是哪一个驱动；若用厂商驱动，应把修复放到真正生效的路径，或明确禁用厂商
`UFSDxe` 并强制走自建驱动。

---

## P1（功能错误或高风险）

### P1-1 超时自动动作固定为“切安卓”，配置 `default` 完全没用 【已修复：解析 DefaultId 到菜单项，超时执行该项动作；找不到回退第一项。】

`Tb710fuMenuConfig.c:389` 解析了 `default` 到 `Config->DefaultId`，但全仓库再没有任何
读取；`Tb710fuMenu.c:1461-1464` 超时后无条件调用 `DoSlotSwitch()`（切安卓槽）。

后果：

- 配置写 `timeout=10`、`default="boot"`，10 秒后仍然切槽进安卓，和配置意图相反；
- `default` 指向 fastbootd/recovery/EDL 也不会执行；
- 若安卓槽不可用，可能切到错误槽。

修法：把 `DefaultId` 解析成菜单项下标/动作，超时执行该动作；`BOOT` 返回 BDS，
`PERMANENT` 才切槽，其余动作走对应 handler。

### P1-2 “启动安卓”确认框显示的槽位和实际切换目标相反 【已修复：确认框与 DoSlotSwitch 共用 GetAndroidSlot()。】

`Tb710fuMenu.c:1378-1384` 用 `mSlotInfo.ActiveSlot`（安卓当前活动槽）算“另一槽”；
`Tb710fuMenu.c:1094-1099` 的 `DoSlotSwitch()` 却用 `Tb710fuSlotDetectUefiSlot()` 算目标。

正常部署（UEFI 在 B、安卓在 A、活动槽 A）时：

- 确认框显示“切到安卓槽 **B**”；
- 实际 `DoSlotSwitch()` 检测到 UEFI 在 B，目标为 **A**。

文案和执行不一致，用户可能因此取消或误判。应抽一个 `GetAndroidSlot()` 供确认框和
`DoSlotSwitch()` 共用；检测失败时不要盲目切换。

### P1-3 默认隐藏菜单后，CDC 命令监听也一起消失了 【已修复：隐藏菜单时注册 10 ms 周期事件继续轮询 CDC。】

`Tb710fuMenu.c:1306-1310` 在无配置/`timeout=0` 且未按音量键时直接
`return EFI_SUCCESS`，而 CDC 的 `SerialPoll()` 只在下面的菜单主循环里调用
（`Tb710fuMenu.c:1457`）。

因此正常开机（菜单隐藏）时，CDC 串口的 `fastbootd`、`fastboot`、`recovery`、`edl`
命令全部不可用；只有按住音量键把菜单叫出来，CDC 命令才生效。若“CDC 也能进入四个目标”
是硬需求，这是功能缺口。

修法：把 CDC 监听放到菜单显示判断之前，或在隐藏路径里保留一个短轮询/后台监听。

### P1-4 EDL 的“平台专用复位”回退在当前固件里必然普通冷复位 【已修复（按方案 1）：SCM 失败留在菜单，不再调用会冷复位的 EfiResetPlatformSpecific。】

`Tb710fuMenu.c:969-997`

当前固件链接的是 `ArmPkg/Library/ArmPsciResetSystemLib`，其
`ResetPlatformSpecific()` 直接 `ResetCold()`，忽略 `DataSize/ResetData`
（`Mu_Basecore/ArmPkg/Library/ArmPsciResetSystemLib/ArmPsciResetSystemLib.c:129-136`）。
所以 SCM `TZ_FORCE_DLOAD` 失败后调用
`gRT->ResetSystem(EfiResetPlatformSpecific, ..., "EDL")` 不会进 9008，而是直接冷重启；
代码后面的“平台复位未接受 EDL，留在菜单”提示永远不会被用户看到。

修法二选一：

1. 当前 PSCI 配置下，SCM 失败就留在菜单并明确报错，不要调用平台专用复位；
2. 换成会解释 `EDL` 的 QCOM `ResetRuntimeDxe`（或自写 ResetArch），再保留该回退。

### P1-5 配置解析不剥离行内注释，常见 TOML 写法会静默丢项 【已修复：引号外剥离 # 行内注释，先剥注释再 Trim。】

`Tb710fuMenuConfig.c:331-378`

只把整行 `#` 当注释，`Trim()` 也不处理 `#`。以下写法都会出问题：

```toml
[boot]                 # 注释 -> 不会被识别为 [boot]
[[entry]]              # 注释 -> 不会被识别为 entry
enabled = false        # 注释 -> 与 "false" 比较失败，按 true 处理
action = "fastbootd"   # 注释 -> Unquote 失败，动作匹配不到，整项被丢弃
```

修法：在引号外扫描 `#` 并截断；先截注释再 Trim/Unquote。section 行也要先剥注释。

### P1-6 固定长度 `CopyMem` 不保证 NUL，后续字符串函数可能越界读 【已修复：CopyAsciiField 强制 NUL，Trim/Unquote 改为手动逐字节移动。】

`Tb710fuMenuConfig.c:375-378` 及 `CopyMem` 写 `Entry.Id/Title/Type/Action/Path`
的多处：

```c
CopyMem (Key, Line, MIN (AsciiStrLen (Line) + 1, sizeof (Key)));
```

当源串长度 ≥ 目标缓冲区时只复制满缓冲区，不写结尾 NUL；随后
`AsciiStrCmp(Key, ...)`、`IsAscii(State->Title)`、`Unquote(Value)` 都可能读到
缓冲区之外。配置里出现超长 `title/path/action` 就会触发。

另外 `Trim()`/`Unquote()` 用 `CopyMem` 处理重叠内存（`Text` 与 `Text+1`），
EDK2 `CopyMem` 不保证 memmove 语义。

修法：统一用 `AsciiStrnCpyS` / 手写带边界复制并强制末字节 `\0`；
`Trim`/`Unquote` 用临时缓冲或 `AsciiStrCpyS`。

### P1-7 `CommitGpt()` 先写主分区项、后写主头，掉电会留下非法主 GPT 【已修复：备份分区项→备份头→主分区项→主头，写完回读头与分区项 CRC。】

`Library/Tb710fuBootSlotLib/Tb710fuBootSlotLib.c:693-745`

顺序是：主分区项 → 备分区项 → 主头 → 备头。若在主分区项写完、主头更新前掉电，
主 GPT 头的 CRC 仍对应旧分区项，主 GPT 非法；只能靠备份 GPT 兜底。
应改成“先写备份项+备份头，再写主项+主头”，保证任一时刻至少有一份完整 GPT；
写完做主/备回读 CRC 校验。

### P1-8 Fastbootd/Recovery 先永久切 A 槽，再写 BCB；BCB 失败会留下半完成状态 【已修复：先写 BCB，成功后再切槽；切槽失败清空 BCB。】

`Tb710fuMenu.c:905-912`、`BootToRecoveryA()`

`EnsureSlotA()` 先改 GPT 活动槽，然后才写 misc BCB。若 BCB 写失败，函数只提示
“写入 misc BCB 失败”并返回菜单，但活动槽已经被改成 A；下次重启不会再回到 UEFI 菜单，
只能靠安卓侧模块把槽切回。

修法：先写 BCB（失败则不动 GPT），成功后再切槽；或在切槽失败/BCB 失败时回滚原活动槽。

### P1-9 CDC `SerialWrite()` 违反 USB Device 协议的发送时序 【已修复：mTxBusy + TxCallback 等待，每块发送后等回调，超时返回 EFI_TIMEOUT。】

`Drivers/Tb710fuCdcDxe/Tb710fuCdcDxe.c:288-294`

`EmbeddedPkg/Include/Protocol/UsbDevice.h` 明确要求：
“Don't call this function again until the TxCallback has been called.”
当前循环把 >512 字节拆成多块后连续 `Send(3, ...)`，`UsbTxCallback` 又是空函数，
第二块可能在第一块尚未被主机取走时覆盖发送缓冲。

菜单里的短字符串通常 <512 字节，所以现在不一定暴露；但这是协议级错误。
修法：维护 `mTxPending`，在 `UsbTxCallback` 里清标志并 `SignalEvent`，
`SerialWrite` 每块发送后等待回调。

### P1-10 槽位切换/EnsureSlotA 不校验目标槽里到底是不是安卓 【已修复（按 UEFI 槽反推）：GetAndroidSlot 检测失败即中止，CheckAndroidSlotA 要求 A 槽为安卓槽；仍未校验 boot 分区魔数。】

`Tb710fuMenu.c:1094-1099`、`891`

`DoSlotSwitch()` 检测不到 UEFI 槽时退化为“活动槽的另一槽”，可能把 UEFI 自己再切一次；
`EnsureSlotA()` 无条件切 A，若 A 里其实是 UEFI FD 而不是安卓内核，fastbootd/recovery
会启动到错误目标。建议切槽前校验目标 `boot`/`recovery` 的内容（安卓 boot 头或
已知 `ANDROID!` 魔数），失败就中止并提示。

---

## P2（健壮性/一致性）

> 下表是审查时的问题描述；逐项修复状态见文末“P2 修复状态”。

| 编号 | 位置 | 问题 |
|---|---|---|
| P2-1 | `Tb710fuMenu.c:1333,1338,1346,1468` | `timeout<0`（等待模式）时按键后 `Refresh(0)`，底部显示“0 秒后自动进入安卓”，而不是“已暂停自动启动”。应统一用 `(TimeoutMs==0)?0xFFFFFFFF:...`。 |
| P2-2 | `Tb710fuMenu.c:1018` | `help` 文本没有列出实际支持的 `slot` 命令。 |
| P2-3 | `Tb710fuBootSlotLib.c:578-589` | BCB 写前没有校验 GPT 头/分区项 CRC，也没有校验 `misc` 分区大小 ≥4096；GPT 损坏时可能写到错误位置。 |
| P2-4 | `Tb710fuBootSlotLib.c:747` | `CommitGpt()` 无条件调用 `BlockIo->FlushBlocks`，协议允许该成员为 NULL；应先判空。 |
| P2-5 | `Tb710fuMenuConfig.c:295-306` | `Config->Found=TRUE` 在 `File->Read` 成功前就置位；读失败会继续用半截 buffer 解析。`Read` 也只调用一次，没循环读满。 |
| P2-6 | `Tb710fuMenuConfig.c:246-260` | 配置从“任意 SimpleFileSystem 卷”读取，第一个命中的卷优先；U 盘/其他 FAT 上的同名文件可能覆盖预期配置，且无签名。 |
| P2-7 | `Tb710fuMenu.c:1300-1316` | 无配置但按住音量键强制显示时，`TimeoutMs` 会退回 PCD 的 10 秒，10 秒后自动切安卓；与文档“仅配置 timeout 才倒计时”不完全一致。 |
| P2-8 | `Tb710fuMenu.c:969-974` | SCM 协议不存在时直接返回，不尝试平台专用复位；SCM 调用失败时才尝试。两条失败路径行为不一致。 |
| P2-9 | `Tb710fuMenu.c:960-967` | `Parameters[]` 只初始化前两个，其余未初始化就传给 SCM；虽然 ParamId 只声明两个参数，仍建议整体 ZeroMem。 |
| P2-10 | `Tb710fuPmicLib.c:351-357` | `WriteChannel()` 先 `CopyMem(&Data, Buffer, ByteCount)`，再检查 `ByteCount > 4`；若调用方传 >4 会先栈越界。应把检查提前。 |
| P2-11 | `Tb710fuI2cLib.c:200-216` | 在任何命令启动前逐字节写 TX FIFO；当 `Length>8` 时 FIFO 满后不会自己排空，循环只能超时。当前只用 1/2 字节未触发，但 `MAX_XFER_BYTES=16` 已允许长写。 |
| P2-12 | `Tb710fuCdcDxe.c:408-412` | `StartCdc()` 失败后仍安装 `SerialIo` 协议；菜单 `mSerial` 非空，`SerialPrint()` 又不检查 `Write()` 返回值，诊断会提示“已发送”但实际没发。 |
| P2-13 | `Tb710fuCdcDxe.c:40-41,113,290` | 宏 `CDC_EP_IN=1`、注释说实际为 3、`Send()` 硬编码 3；IAD 描述符也缺失（设备类 `0xEF/02/01` 应带 IAD），不同主机枚举行为可能不一致。 |
| P2-14 | `Tb710fuSlotDxe.c:45-49` | `ActiveSlot==UNKNOWN` 时三元表达式把它当 B 打印，日志会显示错误的“另一槽”。 |
| P2-15 | `Tb710fuUfsDxe.c:298-305` | `UfsRw()` 把 `Residual` 传回后完全不检查；短读/短写但 OCS=0 时会被当成成功。应校验 `Residual==0` 并比对期望长度。 |
| P2-16 | `Tb710fuDisplayDxe.c:120-140` | `LooksMapped()` 在确认映射前直接读帧缓冲首尾；若 `Display_Reserved` 未建立 CPU 映射，会触发异常而不是优雅返回。 |
| P2-17 | `Tb710fuBootSlotLib.c` | 一次性切槽（`TBSLOT1/2`、`ONESHOT_FILE`）已废弃但代码仍在，和现行“菜单常驻 + 模块回切”设计混淆。 |
| P2-18 | `Scripts/build.sh:36-42` | 目标软链存在但悬空时，`[ -e ]` 为假会继续 `ln -s`，`set -e` 直接失败；也没检查 `Binaries/tb710fu` 是否齐全。 |
| P2-19 | `Android/ksu-module/action.sh:44-70` | 开启驻留并切槽后没有像 `service.sh` 那样回读 `get-current-slot`，HAL 不支持时会误报成功。 |
| P2-20 | `docs/MENU_CONFIG.md:66`、`docs/BOOT_TARGETS.md` | 文档仍写 `android` 返回 BDS，但代码已改成切安卓槽；`default` 示例也暗示会生效，实际未实现。EDL 文档一处说失败留在菜单，实际会冷复位。 |

---

## 处理顺序（按审查时的优先级；不代表当前仍未完成）

1. **P0-1 / P0-2 / P0-3**：先确认实际 UFS 驱动路径；若走自建驱动，补描述符 cache 维护、
   地址页边界 PRDT、`SYNCHRONIZE CACHE`。这三项直接决定 GPT/BCB 是否可靠。
2. **P0-4**：确认厂商 `UFSDxe` 是否抢先发布 BlockIo；否则此前 UFS 修复不生效。
3. **P1-1 / P1-2 / P1-10**：菜单默认动作、确认框槽位、切槽前目标校验。
4. **P1-4**：EDL 在当前 PSCI 固件下不要假装平台复位可用；要么换 QCOM ResetRuntimeDxe。
5. **P1-5 / P1-6**：配置解析器注释与边界，否则实际配置很容易被静默丢弃或越界。
6. **P1-7 / P1-8**：GPT/BCB 写入顺序与失败回滚。
7. **P1-3 / P1-9**：CDC 在隐藏菜单下的可用性、发送时序。

---

## P2 修复状态

已修复：

- P2-1 超时显示统一走 `TimeoutLeft()`；`TimeoutMs==0` 显示“已暂停自动启动”。
- P2-2 `help` 补上 `slot`。
- P2-3 BCB 写前校验主 GPT 头 CRC、分区项 CRC、`misc` 至少 8 个 512B LBA，并检查 Flush 返回值。
- P2-4 `CommitGpt()` 的 `FlushBlocks` 先判空。
- P2-5 配置改为循环读满，读成功后才置 `Found`。
- P2-7 强制显示但无配置 timeout 时无限等待，不再使用 PCD 10 秒兜底。
- P2-8 两条 EDL 失败路径统一为留在菜单；不再尝试平台专用复位。
- P2-9 SCM `Parameters[]` 整体 `ZeroMem`。
- P2-10 PMIC `ByteCount > 4` 检查提前到 `CopyMem` 之前。
- P2-11 I2C 长写先压入前 8 字节并启动命令，再等 FIFO 空位写剩余字节。
- P2-12 `StartCdc()` 失败不再安装 SerialIo；`SerialPrint()` 检查 `Write()` 返回值。
- P2-13 `CDC_EP_IN` 改为 3，`Send()` 使用宏；补 IAD，配置总长度 75。
- P2-14 `UNKNOWN` 活动槽日志不再按 B 打印。
- P2-15 `UfsRw()` 检查 `Residual != 0`。
- P2-16 `LooksMapped()` 先查 GCD，再读帧缓冲首尾。
- P2-18 `build.sh` 检查 `Binaries/tb710fu`，悬空软链先删除。
- P2-19 `action.sh` 切槽后回读 `get-current-slot`。
- P2-20 `docs/MENU_CONFIG.md`、`docs/BOOT_TARGETS.md` 已按当前实现更新。

仍未修复：

- P2-6 配置仍从任意 SimpleFileSystem 卷读取，首个命中优先，无签名；U 盘同名文件可覆盖。
- P2-17 一次性切槽 `TBSLOT1/2`、`ONESHOT_FILE` 死代码仍在。

## 修复中补出的额外问题

1. `Tb710fuSlotDetectUefiSlot()` 原来把 `MZ` 也当作 UEFI 标志。Android 内核的 EFI stub
   同样是 PE，两个槽都可能被标成 UEFI，导致检测失败。已改为只认 FV 基址偏移 0x28 的
   `_FVH`；代价是“无 FV 的纯 PE 固件”不再被识别。
2. 自建 UFS 的 `AllocatePages` 对齐后按整页 `ZeroMem`，可能越过分配页写 1 行 cache；
   已改为只清零实际 `Trl`/`CmdDesc` 大小。
3. `VerifyGptCopy()` 原来只校验 GPT 头 CRC，分区项写坏也可能通过；已补回读分区项 CRC。
4. CDC `SerialWrite()` 出错时没有回写实际发送字节数；已补 `*BufferSize = Offset`。

## 验证状态

- 第一轮 C 修改、字体重生成后的第二轮、Display/GPT 补丁后的第三轮，均编译成功。
- 最终构建日志：`/tmp/build_fix3.log`；`FVMAIN` 99% 满，剩余 2560 字节。
- 最终产物：`Artifacts/SILICIUM_UEFI.fd`，3,145,728 字节，
  SHA-256 `f26ea598b14957255d446a9c9816775f28d2fb7bcfdd95feb62d5421d404a9d8`。
- 所有 UFS/CDC/GPT/BCB/EDL 行为仍未实机验证；不要把“编译通过”当作“功能验证通过”。
- 旧报告中的 I2C-1（TLMM GPIO56/57 未配置）、CDC-1（`SerialReset` 不重置端点）
  仍是已知限制，未在本次修改中处理。
