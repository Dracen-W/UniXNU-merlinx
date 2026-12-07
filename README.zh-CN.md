<p align="center">
  <a href="README.md">English</a> | 简体中文
</p>

# UniXNU-merlinx（iOS 16.7.16 / `20H392`）

构建状态：[![macOS build](https://github.com/Dracen-W/UniXNU-merlinx/actions/workflows/macos.yml/badge.svg?branch=iOS)](https://github.com/Dracen-W/UniXNU-merlinx/actions/workflows/macos.yml) [![路线图](https://img.shields.io/badge/%E8%B7%AF%E7%BA%BF%E5%9B%BE-GitHub%20Project-2A5BD7?logo=github)](https://github.com/users/Dracen-W/projects/4)

**小米 Redmi Note 9（`merlinx`，MediaTek MT6768 / Helio G85）** 的 UniXNU 设备仓库，当前默认分支适配目标为 **iPhone X（`iPhone10,6`，`d221ap`）iOS 16.7.16（`20H392`，XNU `8796.141.3`，Darwin `22.6.0`）**。

> **分支说明：** 默认 `iOS` 分支为当前活跃的 iOS 16.7.16（`20H392`）移植。如需查看早期的 iPadOS 17.7.11（`21H461`）基线，请切换到 [`ipados-stable-version`](https://github.com/Dracen-W/UniXNU-merlinx/tree/ipados-stable-version) 分支。
>
> **文档维护范围说明：** 本次仅同步更新 **`UniXNU-merlinx`（主设备仓库）** 的文档与现况；其余关联/子模块仓库（`UniXNU-MT6768-common`、`NativeEmmc`、`Mali-G52`、`MaliMetal`、`FocalTechTouch-FT8719`、`uefi-merlinx`）的文档**亟待更新**，将在后续阶段统一补齐，暂未改动。

## 当前真机进度（iOS 16.7.16 `20H392`，诚实状态）

| 子系统 | 状态 | 真机实测现状 |
| --- | --- | --- |
| 启动链（`uefi-merlinx` + `DarwinBoot`） | 已真机验证 | 从 `p33` 引导 8 核 XNU `8796.141.3`（`boot.img` 必须 `<= 64 MiB`；BL 拒绝 `fastboot boot`，需 `fastboot flash boot`）。 |
| CPU（`SMP` + `PAN`） | 已真机验证 | `smp=1 cpus=8`（6×A55 + 2×A75，ARMv8.2 非 PAC，4 KiB 页），已启用原生 PAN。XNU 大小核 AMP 双集群调度（`__ARM_AMP__`）尚未启用。 |
| 存储（`NativeEmmc`） | 已真机验证 | 8-bit DDR eMMC 5.1，DMA 约 41.2 MB/s；OS、SystemOS cryptex 与可写 Data 正常挂载。提交 `e48b9e2` 已移除导致初版 Phase 1 DVFS（`99d4fed`）开机变慢的 `IOSleep(1)` 轮询阻塞。 |
| 内存 / Jetsam | 已真机验证 | `owned_memory_size = 1792 MiB`，加入 `jetsam_memlimit_floor_mb=256` 后 `mediaserverd` 等核心守护进程稳定存活，不再触发 Jetsam 批杀（`20638e5` / `a863273` 验证）。 |
| 显示（`NativeLegacyDisplay`） | 已真机验证 | MT6768 OVL0 扫描对齐（1080×2340），可进入锁屏、桌面及应用。应用界面仍存在间歇性卡顿（列为 Step 3 重点）。 |
| GPU（`Mali-G52` + `MaliMetal`） | 已真机验证（部分） | `GPU_ID 0x74021000`，`M1/M2` ABI 验证通过，iOS 16 GPU 合成已跑通；帧节奏与 Mali Job 中断极性（`intpol`）优化留待 Step 3。 |
| 触摸与手势（`FocalTechTouch-FT8719` + `MerlinxHidInput`） | 真机测试中（`b7cd252`） | SPI0 固件加载（`stage 3/3 err 0`）与常规点按/滑动可用；针对 iPhone X 全面屏底部 Home Indicator / 多任务手势的修复（`Touch Valid` + `FromEdgeTip` hook）已在 `b7cd252` 合入，正在真机测试。 |
| 电源 / DVFS（`UniXNU-MT6768-common/power/`） | 真机测试中（`e48b9e2`） | Phase 1 CPU/GPU/eMMC DVFS 与 MT6358 PMIC 压差追踪已在 `99d4fed` 跑通；`e48b9e2` 调整为开机全速拉满至 `DISP FRAME 1 + 15s` 并接入触摸提频。温控与能效细调留待 Phase 2。 |
| 音频与音量 HUD | 待实现 | 实体按键 HID 通路正常，但控制中心音量条拉不动——原因是 `mediaserverd` 尚无可用的 CoreAudio 输出路由（缺少 `Speaker`/`Hawking`/`Codec` 音频插件）。 |
| Wi-Fi / 蓝牙 / 电池 / 基带 | 待实现 | 尚未进入开发阶段；`docs/` 下对应的上游通用参考文档已刻意保留供后续参考。 |

## 文档导航（按主题拆分）

仓库文档已按“当前阶段 / 技术痛点 / 历史归档”清晰拆分：

- **[当前阶段与路线图（`docs/merlinx/status-and-roadmap.md`）](docs/merlinx/status-and-roadmap.md)** — 按 commit 记录的真机里程碑（`a863273` / `99d4fed` / `e48b9e2` / `b7cd252`）、分步推进路线（Step 1–4）及各子模块文档待更新清单。
- **[iOS 16.7.16 技术痛点与踩坑记录（`docs/merlinx/ios16-pitfalls-and-pain-points.md`）](docs/merlinx/ios16-pitfalls-and-pain-points.md)** — `20H392` 阶段实测踩坑与根因分析（`datamigrator` 卡死、Jetsam 内存底线、eMMC `IOSleep` 拖慢开机、MT6358 压差约束、全面屏手势、界面卡顿、音量 HUD 路由等）。
- **[iPadOS 17.7.11 早期移植归档（`docs/merlinx/bringup-quirks-and-pitfalls.md`）](docs/merlinx/bringup-quirks-and-pitfalls.md)** — 早期 iPadOS 17.7.11（`21H461`）阶段的完整踩坑历史记录。
- **[机器可读适配记录（`porting.toml`）](porting.toml)** — 供上游 `UniXNU/UniXNU` 官方文档站同步使用的结构化记录（已通过 `porting-record.py` 校验）。

## 统一配置体系（`CONFIG_XNU_DW_*`）

配置采用三层 Kconfig 片段覆盖机制，由 [`scripts/dw_config.py`](scripts/dw_config.py) 统一解析：

1. **SoC 基线**：`soc:configs/mt6768.config`（`UniXNU-MT6768-common`）
2. **板级通用**：[`configs/merlinx_defconfig`](configs/merlinx_defconfig)
3. **OS 最终覆写**：[`configs/merlinx-iOS16.7.config`](configs/merlinx-iOS16.7.config) *（最高优先级）*

可选的 SMP 调试补丁已归档至 [`patches/xnu/debug-patch/`](patches/xnu/debug-patch/)，默认不包含在 `patches/xnu/series` 中。

## 全部 UniXNU 关联仓库

克隆时请使用 `--recurse-submodules`。与 `merlinx` 移植相关的全部仓库如下：

| 仓库 | 职责 | 文档状态 |
| --- | --- | --- |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | 上游 UniXNU 框架、构建工具链、OS 配置与通用 ARM64 驱动（`ArmCpu`、`ArmDTPlatform`、`DarwinBoot`、`GopFramebuffer`、`XnuPrelink` 等） | 上游维护 |
| [Dracen-W/UniXNU-merlinx](https://github.com/Dracen-W/UniXNU-merlinx) | Redmi Note 9（`merlinx`）主设备仓库（**本仓库**） | **已更新** |
| [Dracen-W/UniXNU-MT6768-common](https://github.com/Dracen-W/UniXNU-MT6768-common) | MT6768 SoC 共享配置、`power/` DVFS 核心与平台支持 | 亟待更新（暂未改动） |
| [Dracen-W/uefi-merlinx](https://github.com/Dracen-W/uefi-merlinx) | `merlinx` UEFI 固件（`Mu-Silicium` 分支）与 BootShim | 亟待更新（暂未改动） |
| [Dracen-W/NativeEmmc](https://github.com/Dracen-W/NativeEmmc) | 原生 eMMC 5.1 存储驱动（`drivers/NativeEmmc`） | 亟待更新（暂未改动） |
| [Dracen-W/Mali-G52](https://github.com/Dracen-W/Mali-G52) | Mali-G52 r1 MC2 内核态 GPU 驱动（`drivers/MaliG52`） | 亟待更新（暂未改动） |
| [Dracen-W/MaliMetal](https://github.com/Dracen-W/MaliMetal) | Mali-G52 用户态 Metal / `metal2vulkan` 前端（`drivers/MaliMetal`） | 亟待更新（暂未改动） |
| [Dracen-W/FocalTechTouch-FT8719](https://github.com/Dracen-W/FocalTechTouch-FT8719) | FocalTech FT8719 SPI0 触摸驱动（`drivers/FocalTechTouch`） | 亟待更新（暂未改动） |

## 许可证

BSD-2-Clause-Patent，详见 [LICENSE](LICENSE)。
