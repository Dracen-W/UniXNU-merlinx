# UniXNU-merlinx iOS 16.7.16（`20H392`）技术痛点与踩坑记录

返回：[README.zh-CN.md](../../README.zh-CN.md) | [当前阶段与路线图](status-and-roadmap.md) | [iPadOS 17.7.11 历史踩坑归档](bringup-quirks-and-pitfalls.md)

本文档专门记录从 iPadOS 17.7.11 迁移至 **iPhone X（`iPhone10,6` / `d221ap`）iOS 16.7.16（`20H392`，XNU `8796.141.3`）** 之后遇到的关键技术痛点、实测根因与当前规避/修复方案。

---

## 1. 启动阶段：`datamigrator` 107s 卡死与 `disabled_xml[]` 一致性

- **现象**：在 `a863273` 之前的早期构建中，系统在苹果 Logo 阶段卡死，约 `107s` 处停在 `com.apple.datamigrator`。
- **根因**：`patches/xnu/zzyb-native-cryptex-os-view.patch` 中的 `disabled_xml[]` 禁用了部分 `datamigrator` 依赖的系统守护进程，同时未禁用容易引起阻塞的 `iconservicesagent`。
- **修复**：同步 `disabled_xml[]`（禁用 `iconservicesagent`，重新启用 `dataaccessd`、`mobile.softwareupdated`、`atc`、`homed` 等 8 个守护进程）。提交 `a863273` 验证可稳定在 ~179s 进入锁屏。

## 2. 内存与 Jetsam：1792 MiB 物理内存下的进程批杀

- **现象**：`merlinx` 分配给 XNU 的内存为 `owned_memory_size = 0x70000000`（1792 MiB），iOS 16 默认 Jetsam 策略会在启动和切应用时频繁触发 `R1:7` / `R25:1` 杀掉 `mediaserverd` 等常驻服务。
- **修复**：引入 `jetsam_memlimit_floor_mb=256` 内核补丁。提交 `20638e5` / `a863273` 实测连续运行 297s 内 `mediaserverd` 全程存活，0 次 `UG-FAULT`、0 次 `R25:1`、0 次 `R1:7` Jetsam 强杀。

## 3. 存储与开机耗时：`NativeEmmc` 内 `IOSleep(1)` 引发定时器合并拖慢

- **现象**：合入初版 Phase 1 DVFS（`99d4fed`）后虽然调频正常工作，但到达锁屏耗时从 `a863273` 的 `179s` 暴涨到 `361s`；同时 5 分钟内发生 3231 次 DVFS 切换。
- **根因**：`NativeEmmc::pollPause()` 在持有 `gControllerLock` 期间调用了 `IOSleep(1)`，受 XNU 定时器合并（timer coalescing）影响，每次 1 ms 睡眠实际被拉长数倍，把海量 eMMC page-in 串行拖慢，顺带把 `220s` 的开机全速保护窗口提前耗尽。
- **修复（Step 1 / `e48b9e2`）**：移除 `pollPause()` 中的 `IOSleep(1)`；将开机全速保持改为以 `DISP FRAME 1 + 15s` 为退出条件；将 DVFS 轮询节拍稳定为 40 ms，并接入触摸按下提频（touch boost）。

## 4. 电源与调频：MT6358 PMIC VSRAM/VPROC 压差铁律

- **硬件硬约束**：
  - MT6358 电压步进为 `500000 uV + step * 6250 uV`，上限 `step = 99`（`1118.75 mV`）。
  - `VSRAM >= 850 mV`（`step >= 56`），且必须全程满足 `100 mV <= VSRAM - VPROC <= 200 mV`（除非 `VSRAM` 已顶到 `step = 99` 上限）。
  - `A55-LL`（`500–1700 MHz`）与 `CCI`（`500–1187 MHz`）共享 `VPROC12` / `VSRAM_PROC12`，升降压必须先升 `VSRAM` 再升 `VPROC`、先降 `VPROC` 再降 `VSRAM`，且对两个域取最大电压需求。
- **当前状态**：已在 `UniXNU-MT6768-common/power/` 中实现并通过 ASan/UBSan 单元测试（0 次压差违例）与 `99d4fed` 真机验证；温控（`0x1100b000` 8 路热敏传感器）与能效策略留待 Phase 2。

## 5. 全面屏手势失灵：无法从底边上滑退出应用

- **现象**：iPhone X（`home-button-type = 2`，`thin-bezel = 1`）配置文件下，常规点按与滑动正常，但进入 App 后从屏幕最底边上滑完全无法呼出 Home Indicator 或多任务切换器。
- **根因（三重叠加）**：
  1. `MerlinxHidInput.cpp` 上报触点时 `f[0] = tipDown ? 1U : 2U`，导致按下帧的 `Touch Valid (0x47)` 位为 `0`。
  2. iOS 16 `SpringBoard` 边缘手势识别器依赖 `IOHIDEvent` 的 `kIOHIDDigitizerEventFromEdgeTip`（`0x800`）标志，原驱动未在底边/侧边起手时注入该标志。
  3. 缺少 `DigitizerCollectionDispatch = true` 以及 `SurfaceWidth` / `SurfaceHeight` 几何属性。
- **修复（Step 2 / `b7cd252`）**：修复 `Touch Valid` 标志、补齐属性，并通过 `20H392` 实测校验的 `IOHIDEventDriver::dispatchEvent` vtable slot `198`（`+0x630`）在边缘起手时设置 `0x800` 标志。

## 6. 应用界面卡顿（待 Step 3 解决）

当前已定位出 4 个主要瓶颈，计划在 Step 3 逐项治理：

1. **未启用 XNU AMP 大小核调度**：目前 6×A55 与 2×A75 仍按同构 SMP 调度，前台 UI 线程容易落到 A55 小核，需要启用 `__ARM_AMP__=1` 将前台 UI/渲染线程优先引导至 2×A75。
2. **显示帧节奏与缓冲深度**：尚未开启 `vsync-fixed=1` 与足够的交换队列深度（`>= 2`）及 `CAMetalLayer maximumDrawableCount >= 3`，加上 GPU 完成回调 fence watcher 线程优先级未继承请求线程 QoS。
3. **Mali-G52 Job 中断极性**：MT6768 的 Mali Job IRQ（SPI 276）为低电平有效，需要在 `intpol`（`0x0c53a650`）翻转极性以消除轮询延迟。
4. **触摸上报方式**：当前仍以轮询为主，后续改为中断驱动推送可进一步降低跟手延迟。

## 7. 控制中心音量条无法拖动（音频路由缺失，待 Step 4 解决）

- **现象**：实体电源键和音量键 HID Report 正常触发，但控制中心音量条拖动无响应。
- **根因**：不是 HID 按键故障，而是 `mediaserverd` 中没有任何可用的音频输出设备。iOS 16 `VirtualAudio.plugin` 要求 CoreAudio 侧提供包含 `"Speaker"`、`"Hawking"`、`"Codec"` 合约的用户态 `AudioServerPlugIn`（且需适配 MT6768 13 MHz 与 Apple 24 MHz CoreAudio 时基差异）。

## 8. `p33` 启动分区 64 MiB 体积红线

- **约束**：`merlinx` 的 `p33` 启动分区镜像 `boot.img` 必须 `<= 64 MiB`（当前固定为 `62.59 MiB`），且 Bootloader 拒绝 `fastboot boot`，每次测试必须刷入 `boot`。
- **做法**：CI 编出的原始 prelinked `kernel.macho` 约 `57.2 MiB`；打包进 FAT32 `boot.img` 前需剥离 `__LINKEDIT`（并按 4 KiB 对齐前移后续 `__PRELINK_*` 段偏移，清空 `LC_SYMTAB` / `LC_DYSYMTAB`），精简后约 `47.55 MiB`。
