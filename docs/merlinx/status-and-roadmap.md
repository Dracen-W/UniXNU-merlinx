# UniXNU-merlinx 当前阶段与分步路线图（iOS 16.7.16 / `20H392`）

返回：[README.zh-CN.md](../../README.zh-CN.md) | [README.md](../../README.md) | [技术痛点与踩坑记录](ios16-pitfalls-and-pain-points.md) | [设备硬件与兼容矩阵](hardware-compatibility.md)

## 1. 当前所处阶段（Step 3c 全部真机验收通过）

截至提交 `a237899`（配合 `Mali-G52@a8efb46`、`MaliMetal@763ffaa`、`uefi-merlinx@4d3a665`），`merlinx` 已完成 **Step 1 → Step 3c** 的全部核心里程碑，进入 **Step 4（性能提频、启动加速、外设与音频生态补齐）**：

- **Step 1 / 2（`e48b9e2` + `b7cd252`，已真机验证）**：移除 `NativeEmmc::pollPause()` 的 `IOSleep(1)` 阻塞，开机全速保持窗口改为 `DISP FRAME 1 + 15s` 并接入触摸提频；修复 iPhone X 全面屏底部 Home Indicator / 多任务边缘手势（`Touch Valid` + `FromEdgeTip` `0x800` hook）。
- **Step 3b（`uefi-merlinx@4d3a665` + `4d932e5`，已真机验证）**：可用物理内存由 `1792 MiB` 扩展至 **3 GiB**，大幅缓解多任务与前台应用的 Jetsam 压力。
- **Step 3c（`fcf5760`..`a237899`，已真机验证）**：
  - **AMP 6E+2P 大小核调度**：启用 `__ARM_AMP__=1`、`armcpu-edge=1` 与 `armcpu-self-ipi=1`，彻底消除 `wait_while_equals32` AMP IPI panic（全程 0 panic）。
  - **Mali-G52 中断与显示层零撕裂 VSync**：翻转 MT6768 `intpol`（`0x0c53a650`）跑通 GIC `JOB` IRQ（`INTID 308`）唤醒（`Mali-G52@5c802ca`）；实现 MT6768 OVL0 硬件双缓冲 Write-then-Wait `FME_CPL` 翻页 + `NativeLegacyDisplay` CPU 拷贝前 `gpuWrote()` GPU fence 同步（`Mali-G52@cd31fe9`/`a8efb46`），实测 `sync=600 tmo=0`、`gpu_waits=436/600`，**画面零撕裂**。
  - **MaliMetal 0-Respring 稳定性**：合入 `purgeHold:NO` 配对泄漏修复（`d722306`）、`IOSurface` usecount 修复（`f02d274`）及 `0001-ios-disable-host-shadow-splice.patch`（`763ffaa`），340 秒以上交互实测 **0 次 SpringBoard Respring**。

## 2. 分步推进计划

| 阶段 | 目标 | 当前状态 | 关键动作 |
| --- | --- | --- | --- |
| **Step 1** | 开机速度恢复 + DVFS 平滑化 | **已真机验证**（`e48b9e2` / `NativeEmmc@5f489a0`） | 移除 eMMC `IOSleep(1)`；开机全速保持至 `DISP FRAME 1 + 15s`；40 ms DVFS 节拍 + 触摸提频。 |
| **Step 2** | 全面屏底部手势（返回桌面 / 多任务） | **已真机验证**（`b7cd252`） | 修正 `MerlinxHidInput` 触点标志与 `FromEdgeTip`（`0x800`）注入，补齐 digitizer 几何属性。 |
| **Step 3b** | 3 GiB 内存扩展 | **已真机验证**（`uefi-merlinx@4d3a665` + `4d932e5`） | 放宽 UEFI/DarwinBoot 内存映射窗口，将 XNU 可用内存提升至 3 GiB。 |
| **Step 3c** | AMP 大小核、Mali IRQ、零撕裂 VSync 与 0-Respring | **已真机验证**（`a237899` / `Mali-G52@a8efb46` / `MaliMetal@763ffaa`） | `__ARM_AMP__=1` + `armcpu-self-ipi=1`；OVL0 双缓冲 + GPU fence 同步；Mali `intpol` `INTID 308`；`MaliMetal` `purgeHold` + `shadow_splice` 修复。 |
| **Step 4a** | 动画流畅度与启动提速 | **进行中** | 已合入 `400–850 MHz` GPU 无级 DDS 调频（`UniXNU-MT6768-common@713890e`，`850 MHz` 临时上限，待 Phase 2 温控后放开至 `950 MHz`）；剩余项：触摸改为中断推送（`fts_board_irq_wait`）、启用 `cs-lazy=1` 缩短开机与应用冷启动耗时。 |
| **Step 4b** | USB 双向通道与背光控制 | 后续排期 | 补齐 USB CDC-ECM / `usbmuxd` 双向通信；接入面板背光控制。 |
| **Step 4c** | 音频路由、音量 HUD 与扬声器外放 | **已真机验证** | MT6768 AFE DL1 + I2S3（`0x0A09`）+ 通用 CoreAudio HAL 迁入 `UniXNU-MT6768-common`，`MerlinxAudio` 驱动 CS35L41 B2 SmartPA 真机发声，音量 HUD 与控制中心滑块完全正常。 |
| **Step 4d** | Phase 2 温控/休眠与无线/电池 | 远期排期 | MT6768 8 路热敏温控（`0x1100b000`）与休眠功耗管理；PMIC 电池电量上报；MT6768 Connsys Wi-Fi / 蓝牙适配。 |

## 3. 子模块与关联仓库文档状态

截至 Step 3c 收尾，全部 7 个自维护仓库文档均已与远端最新提交同步对齐：

- `Dracen-W/UniXNU-merlinx`（`a237899`）：已更新（本仓库）。
- `Dracen-W/uefi-merlinx`（`4d3a665`）：已更新（3 GiB RAM 与 `p33` 启动流程）。
- `Dracen-W/UniXNU-MT6768-common`（`bea379f`）：已更新（`power/` DVFS 架构、C ABI、MT6358 压差规则与 OPP 表，补齐中英双语）。
- `Dracen-W/NativeEmmc`（`5f489a0`）：已更新（时钟门控、QoS 自旋预算与去 `IOSleep(1)` 设计，补齐中英双语）。
- `Dracen-W/Mali-G52`（`a8efb46`）：已更新（`intpol` `INTID 308` 中断与 `native_adreno_fences_detail` 显示同步）。
- `Dracen-W/MaliMetal`（`763ffaa`）：已更新（`purgeHold` 泄漏、`IOSurface` usecount 与 `shadow_splice` `SIGSEGV` 修复）。
- `Dracen-W/FocalTechTouch-FT8719`（`85f4366`）：已更新（统一真机验证状态、全面屏手势协作与 Step 4 中断推送计划）。
