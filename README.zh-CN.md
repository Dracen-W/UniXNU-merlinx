<p align="center">
  <a href="README.md">English</a> | 简体中文
</p>

# UniXNU-merlinx（iOS 16.7.16 / `20H392`）

> **开发暂时停止说明（2026 年 12 月）：** 本仓库已完成阶段性真机验证，目前暂时停止主动开发（暂以只读状态保留），以避免在 Redmi Note 9（`merlinx`）上与社区同类工作重复投入；后续如因特定需求或其他因素，仍可能视情况恢复推进。同机型的其他相关移植项目可参考 [Yousef13710/IOS-for-Merlinx](https://github.com/Yousef13710/IOS-for-Merlinx) 与 [Gytis283123/ios-merlin-merlin-2](https://github.com/Gytis283123/ios-merlin-merlin-2)。所有代码、提交历史、真机验证补丁与踩坑文档均完整保留供后续参考。

构建状态：[![macOS build](https://github.com/Dracen-W/UniXNU-merlinx/actions/workflows/macos.yml/badge.svg?branch=iOS)](https://github.com/Dracen-W/UniXNU-merlinx/actions/workflows/macos.yml) [![路线图](https://img.shields.io/badge/%E8%B7%AF%E7%BA%BF%E5%9B%BE-GitHub%20Project-2A5BD7?logo=github)](https://github.com/users/Dracen-W/projects/4)

**小米 Redmi Note 9（`merlinx`，MediaTek MT6768 / Helio G85）** 的 UniXNU 设备仓库，当前默认分支适配目标为 **iPhone X（`iPhone10,6`，`d221ap`）iOS 16.7.16（`20H392`，XNU `8796.141.3`，Darwin `22.6.0`）**。

> **分支说明：** 默认 `iOS` 分支为当前活跃的 iOS 16.7.16（`20H392`）移植。如需查看早期的 iPadOS 17.7.11（`21H461`）基线，请切换到 [`ipados-stable-version`](https://github.com/Dracen-W/UniXNU-merlinx/tree/ipados-stable-version) 分支。

## 当前暂停时真机进度（iOS 16.7.16 `20H392` — Step 5）

| 子系统 | 状态 | 真机实测现状 |
| --- | --- | --- |
| 启动链（`uefi-merlinx` + `DarwinBoot`） | 已真机验证（`4d3a665`） | 从 `p33` 引导 8 核 XNU `8796.141.3`（`boot.img` 必须 `<= 64 MiB`；BL 拒绝 `fastboot boot`，需 `fastboot flash boot`）。 |
| CPU（`AMP 6E+2P` + `PAN`） | 已真机验证（`a237899`） | `__ARM_AMP__=1` 大小核双集群调度（6×Cortex-A55 + 2×Cortex-A75，ARMv8.2 非 PAC，4 KiB 页），`armcpu-edge=1`、`armcpu-self-ipi=1`（0 次 IPI panic），原生 PAN 开启。 |
| 内存 / Jetsam | 已真机验证（`4d932e5`） | **3 GiB 可用内存**（`uefi-merlinx@4d3a665` + `4d932e5`），配合 `jetsam_memlimit_floor_mb=256`，340 秒以上交互运行 0 次 SpringBoard Respring。 |
| 存储（`NativeEmmc`） | 已真机验证（Step 4/5） | 8-bit HS200 eMMC 5.1（DMA 约 `164.3 MB/s`，`INTID 132` 中断唤醒）；OS、SystemOS cryptex 与持久化 Data 正常挂载。 |
| 显示（`NativeLegacyDisplay` + OVL0） | 已真机验证（`a237899`） | MT6768 OVL0 硬件双缓冲（`buf0=0x7d784000`、`buf1=0x7e140000`，Write-then-Wait `FME_CPL`）+ `gpuWrote()` GPU fence 同步（`sync=600 tmo=0`、`gpu_waits=436/600`）。**零画面撕裂**，锁屏、桌面、图标缩放动画与多任务切换正常渲染。 |
| GPU（`Mali-G52` + `MaliMetal`） | 已真机验证（`a8efb46` / `763ffaa`） | `GPU_ID 0x74021000`，MT6768 `intpol` `INTID 308` 中断唤醒（`5c802ca`）、显示层全局 fence 同步（`cd31fe9`/`a8efb46`），以及 `purgeHold` + `IOSurface` usecount + `shadow_splice` 修复（`d722306`/`f02d274`/`763ffaa`），实现 **0 Respring**。 |
| 触摸与手势（`FocalTechTouch-FT8719` + `MerlinxHidInput`） | 已真机验证（`b7cd252`） | SPI0 固件加载（`stage 3/3 err 0`、`id8719 ver10`）、实时多点触控（`FTS-HID`）以及 iPhone X 底部 Home Indicator / 多任务边缘手势（`Touch Valid` + `FromEdgeTip` `0x800` hook）。中断推送留待 Step 4。 |
| 电源 / DVFS 与温控（`UniXNU-MT6768-common/power/`） | 已真机验证（Step 5） | CPU/GPU/CCI DVFS 与 MT6358 PMIC 压差追踪、400–850 MHz GPU 无级 DDS 调频，以及 MT6768 8 路温度传感器 + 4 档迟滞限频（真机实测 `70°C -> L1`、`64.5°C -> L0` 回退）。 |
| USB 通道与背光（`MerlinxBacklight`） | 已真机验证（Step 4/5） | Mode A MUSB EP0 日志/命令通道可用（`merlinx_usb_log.py`）；KTD3136 I2C 屏幕背光控制已真机验证。 |
| 音频与音量 HUD（`UniXNU-MT6768-common/audio/` + `MerlinxAudio`） | 已真机验证（Step 4c） | 端到端扬声器发声真机通过：MT6768 AFE DL1 + I2S3（`0x0A09`，48 kHz 16-bit）+ Cirrus Logic CS35L41 B2 SmartPA（SPI3）与 CoreAudio `AudioServerPlugIn` 全链路贯通，音量 HUD、实体音量键与控制中心滑块均正常；3.5 mm 耳机与麦克风留待后续。 |
| 电池（`MerlinxBattery` + MT6358 AUXADC） | 内核层已验证（Step 5） | MT6358 PMIC AUXADC（`BATADC`/`VCDT`/`BAT_TEMP`）+ 101 点 OCV 查表与 `IOPMPowerSource` 注册均已真机跑通（`90–99%`、`4.30–4.40 V`、`36.6–38.2°C`）；暂停前 iOS 16 `powerlogHelperd` 与状态栏图标显示尚未完全打通。 |
| Wi-Fi / 蓝牙 / 基带 | 未实现 | 暂未实现；`docs/` 下的上游参考文档完整保留供后续参考。 |

## 文档导航

- **[设备硬件与兼容矩阵（`docs/merlinx/hardware-compatibility.md`）](docs/merlinx/hardware-compatibility.md)** — 屏幕/触控批次差异（FT8719 vs Novatek）、CS35L41 功放与安全降级、MT6768 eMMC 5.1 通用性与硬件自查命令。
- **[当前阶段与路线图（`docs/merlinx/status-and-roadmap.md`）](docs/merlinx/status-and-roadmap.md)** — 截至 Step 3c（`a237899`）的真机验证里程碑与 Step 4 推进计划。
- **[iOS 16.7.16 技术痛点与踩坑记录（`docs/merlinx/ios16-pitfalls-and-pain-points.md`）](docs/merlinx/ios16-pitfalls-and-pain-points.md)** — `20H392` 阶段实测踩坑与根因分析（`datamigrator`、Jetsam、eMMC 阻塞、MT6358 压差、全面屏手势、AMP `self-ipi`、OVL0 VBlank + GPU fence 撕裂、`shadow_splice` `SIGSEGV`、GPU 提频 `586 MHz` 上限、音量 HUD 路由等）。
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
| [Dracen-W/UniXNU-MT6768-common](https://github.com/Dracen-W/UniXNU-MT6768-common) | MT6768 SoC 共享配置、`power/` DVFS 核心与平台支持 | **已更新** |
| [Dracen-W/uefi-merlinx](https://github.com/Dracen-W/uefi-merlinx) | `merlinx` UEFI 固件（`Mu-Silicium` 分支，3 GiB 内存）与 BootShim | **已更新** |
| [Dracen-W/NativeEmmc](https://github.com/Dracen-W/NativeEmmc) | 原生 eMMC 5.1 存储驱动（`drivers/NativeEmmc`） | **已更新** |
| [Dracen-W/Mali-G52](https://github.com/Dracen-W/Mali-G52) | Mali-G52 r1 MC2 内核态 GPU 驱动（`drivers/MaliG52`） | **已更新** |
| [Dracen-W/MaliMetal](https://github.com/Dracen-W/MaliMetal) | Mali-G52 用户态 Metal / `metal2vulkan` + PanVK 图形栈（`drivers/MaliMetal`） | **已更新** |
| [Dracen-W/FocalTechTouch-FT8719](https://github.com/Dracen-W/FocalTechTouch-FT8719) | FocalTech FT8719 SPI0 触摸驱动（`drivers/FocalTechTouch`） | **已更新** |

## 许可证

BSD-2-Clause-Patent，详见 [LICENSE](LICENSE)。
