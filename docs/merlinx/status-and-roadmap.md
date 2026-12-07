# UniXNU-merlinx 当前阶段与分步路线图（iOS 16.7.16 / `20H392`）

返回：[README.zh-CN.md](../../README.zh-CN.md) | [README.md](../../README.md) | [技术痛点与踩坑记录](ios16-pitfalls-and-pain-points.md)

## 1. 当前所处阶段

目前 `merlinx`（MT6768 / Helio G85）已经跨越“能否点亮进入 iOS 16 桌面”的早期阶段，进入**交互可用性与性能/流畅度打磨阶段**：

- **提交 `20638e5` / `a863273`（已真机验证）**：修复 `disabled_xml[]` 中 `datamigrator` 107s 阻塞并加入 Jetsam 内存底线（`jetsam_memlimit_floor_mb=256`），约 `179.12s` 到达锁屏，`mediaserverd` 全程稳定存活，0 次 Jetsam 批杀。
- **提交 `9719b38`..`99d4fed`（已真机验证）**：合入 Phase 1 CPU/GPU/eMMC DVFS（`UniXNU-MT6768-common/power/`），MT6358 PMIC 压差追踪与动态调频在真机跑通，但暴露出 eMMC `IOSleep(1)` 拖慢开机（`179s -> 361s`）与触摸提频未接入的问题。
- **提交 `e48b9e2` + `b7cd252`（当前实测中，Step 1 + Step 2 合并）**：
  - 移除 `NativeEmmc::pollPause` 的 `IOSleep(1)`，并将开机全速保持窗口改为 `DISP FRAME 1 + 15s`，同步接入触摸按下提频（touch boost）与 40 ms DVFS 节拍。
  - 修复 iPhone X 全面屏手势（`Touch Valid (0x47)=1`、`IOHIDEventDriver::dispatchEvent` slot 198 的 `kIOHIDDigitizerEventFromEdgeTip` `0x800` hook、`DigitizerCollectionDispatch=true`、`SurfaceWidth`/`SurfaceHeight`）。

## 2. 分步推进计划（一个一个来）

| 阶段 | 目标 | 当前状态 | 关键动作 |
| --- | --- | --- | --- |
| **Step 1** | 开机速度恢复 + DVFS 平滑化 | 已编译通过（`e48b9e2`），真机测试中 | 移除 eMMC `IOSleep(1)`；开机全速保持到 `DISP FRAME 1 + 15s`；40 ms DVFS 周期 + 触摸提频。 |
| **Step 2** | 全面屏底部手势（返回桌面 / 多任务） | 已编译通过（`b7cd252`），真机测试中 | 修正 `MerlinxHidInput` 触点标志与边缘手势标志注入，补齐 digitizer 几何属性。 |
| **Step 3** | 消除应用界面剩余卡顿 | **下一步** | 启用 XNU AMP 大小核双集群调度（`__ARM_AMP__=1`，前台 UI 优先调度至 2×A75）；显示层 `vsync-fixed=1` / 交换队列深度 `>= 2` / 3 drawables；MT6768 `intpol`（`0x0c53a650`）修正 Mali Job IRQ（SPI 276）极性；触摸改为中断推送并评估 GPU fence watcher QoS 继承。 |
| **Step 4** | 启动加速、音频、Phase 2 能效与子模块文档 | 后续排期 | `cs-lazy=1` 缩短开机；用户态 CoreAudio `AudioServerPlugIn`（暴露 `Speaker`/`Hawking`/`Codec` 路由并处理 MT6768 13 MHz vs 24 MHz 时钟）；Phase 2 DVFS 温控（`0x1100b000` 8 路热敏）与能效细调；Wi-Fi / 蓝牙 / 电池接入；补齐各子模块仓库文档。 |

## 3. 子模块与关联仓库文档状态（亟待更新清单）

为了避免在驱动接口快速迭代期间维护多份过期说明，本次只更新了主设备仓库 `UniXNU-merlinx`。以下仓库文档**亟待更新**，已列入 Step 4 统一整理：

- `Dracen-W/UniXNU-MT6768-common`：待补充 `power/` DVFS 架构、C ABI（`dw_dvfs_abi.h`）、MT6358 压差规则与 OPP 表说明。
- `Dracen-W/NativeEmmc`：待补充时钟门控、QoS 提示接口与无 `IOSleep` 轮询设计说明。
- `Dracen-W/Mali-G52`：待补充空闲电源门控、QoS 映射、频率档位与 `intpol` 中断说明。
- `Dracen-W/MaliMetal`：待补充 iOS 16.7.16（`20H392`）`_MTLDevice` ABI 适配、addon 构建与打包说明。
- `Dracen-W/FocalTechTouch-FT8719`：待补充 SPI0 固件加载、与 `MerlinxHidInput` 协作及后续中断推送说明。
- `Dracen-W/uefi-merlinx`：待同步当前 `p33` 启动流程与 64 MiB 镜像约束说明。
