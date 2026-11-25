# 配置驱动的 UEFI 菜单

UEFI 只负责“读配置、画菜单、执行动作”，菜单项本身来自固件配置，不再硬编码在代码里。

## 默认不显示

- 没有配置、或配置里 `[boot] timeout = 0`：直接返回 BDS 继续启动，不画菜单。
- 开机时按住音量上或音量下：强制显示菜单（即使配置为 0）。
- `timeout > 0`：显示菜单并倒计时。
- `timeout < 0`：显示菜单并一直等待。

这样正常开机不会看到菜单；需要维护时按住音量键即可。

## 配置文件

路径固定为任意已发布 SimpleFileSystem 卷上的：

```
\EFI\UniXNU\unixnu.toml
```

解析器只实现菜单需要的 TOML 子集：

```toml
version = 1

[boot]
timeout = 0
default = "boot"

[[entry]]
id = "boot"
title = "Boot UniXNU"
type = "xnu"

[[entry]]
id = "fastbootd"
title = "Fastbootd (A)"
type = "action"
action = "fastbootd"

[[entry]]
id = "fastboot"
title = "Bootloader"
type = "action"
action = "fastboot"

[[entry]]
id = "recovery"
title = "Recovery (A)"
type = "action"
action = "recovery"

[[entry]]
id = "edl"
title = "EDL 9008"
type = "action"
action = "edl"
```

支持的 `type`：`xnu`、`linux`、`efi`（都按“继续当前启动链”处理）、`action`。
`action` 支持：

| action | 行为 |
|---|---|
| `boot` / `exit` | 返回 BDS 继续启动 |
| `android` / `permanent` / `switch` | 永久切到安卓槽并重启（开机后由安卓模块切回） |
| `fastbootd` | 先写 BCB `boot-fastboot`，成功后再切 A 槽 |
| `fastboot` / `bootloader` | 只写 BCB `bootonce-bootloader`，不改 GPT |
| `recovery` | 先写 BCB `boot-recovery` + `recovery\n`，成功后再切 A 槽 |
| `edl` / `9008` | SCM `TZ_FORCE_DLOAD`；失败时留在菜单，不再假装平台复位可用 |
| `slot` / `info` | 槽位信息 |
| `diag` / `cdc` | 串口诊断 |
| `reset` / `reboot` | 热重启 |
| `shutdown` / `poweroff` | 关机 |

`enabled = false` 可隐藏某一项。

`[boot] default` 指向某个 `entry.id`，超时后执行该菜单项的动作；找不到时回退到第一项。
`timeout = 0`：默认隐藏菜单，也不自动执行；`timeout < 0`：显示菜单并一直等待按键。
强制显示（按住音量键）但配置没写 timeout 时同样一直等待，不使用任何内置兜底秒数。

## 标题与字库

内置中文标题覆盖所有动作；配置里的 `title` 如果是纯 ASCII，会原样显示。
中文 `title` 需要重新生成字库（`Scripts/gen_chinese_font.py` 只收录源码里出现过的字符），
所以当前建议配置标题用英文，副标题继续用内置中文说明。

## 与 UniXNU 的关系

字段名与 UniXNU 的 `[[entry]]` 一致，但这里只消费菜单子集；`path`、`args`、`confirm`、
`[[driver]]` 等由 UniXNU 自己的启动管理器处理。UEFI 不尝试解释或执行它们。
