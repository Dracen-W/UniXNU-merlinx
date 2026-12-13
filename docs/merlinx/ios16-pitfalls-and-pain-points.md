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

## 6. Step 3c 根因复盘：AMP IPI、画面撕裂与 Respring（已解决）

1. **AMP 大小核 `wait_while_equals32` IPI panic**：启用 `__ARM_AMP__=1`（6×A55 + 2×A75）并开启 `armcpu-spi-ipi=1` 后，跨核 IPI 偶发超时 panic。在 `board.toml` 中切换为 **`armcpu-self-ipi=1`**（`ddca717`）后彻底消除（0 panic）。
2. **顽固画面撕裂（双重根因叠加）**：
   - **主因（GPU/CPU `IOSurface` 竞态）**：iOS `backboardd` 在 Metal command buffer 进入 `scheduled`（而非 Mali-G52 完成渲染）时就提交 `IOMobileFramebufferSwapSubmit`。此前 CPU 拷贝路径从未调用 `gpuWrote()`，且 `Mali-G52` 未导出全局 fence 钩子，导致 CPU 把半渲染帧直接拷入 OVL0。修复：在 `Mali-G52` 导出 `native_adreno_fences`（`cd31fe9`）与 `native_adreno_fences_detail`（`a8efb46`，避免被 `MerlinxStubs.c` 弱符号返回 `0` 遮蔽），并在 `NativeLegacyDisplay` 拷贝前检查 `gpuWrote(request)`（`126f907`/`a237899`）。
   - **次因（OVL0 VBlank 窗口过冲）**：MT6768 OVL0 运行在 shadow register 模式（`OVL_EN=0x1`，SOF 锁存新地址）。先等 VBlank 再写地址会因 `IOSleep(1)`（~1 ms）越过仅 ~0.15–0.30 ms 的 VBlank 窗口而落入活跃扫描期（`sta=0x1e`）。修复：恢复 **Write-then-Wait**（先写 `OVL_L3_ADDR` 再等 `FME_CPL`），真机实测 `sync=600 tmo=0`、`gpu_waits=436/600`，画面零撕裂。
3. **SpringBoard 多任务 `SIGSEGV` Respring**：在修复 `purgeHold:NO` 配对泄漏（`MaliMetal@d722306`）与 `IOSurface` usecount 锁页（`MaliMetal@f02d274`）后，非 64 字节行对齐的 `IOSurface`（如 `756×1638` 多任务卡片，`bytesPerRow = 3024`）仍会触发 `metal2vulkan` 异步 CPU `shadow_splice`（`MergeDrain::run -> store_differing`）访问已解映射 VA 崩溃。通过 `patches/metal2vulkan/0001-ios-disable-host-shadow-splice.patch`（`MaliMetal@763ffaa`）将其留在 GPU `ShadowMerge` 路径后实现 **0 Respring**。
4. **GPU 提频卡在 `586 MHz`（已由 `UniXNU-MT6768-common@713890e` 解决）**：Step 3c 真机日志曾出现高频动画期间 GPU DVFS 停在 `586 MHz` 的问题；现已合入 `400–850 MHz` 无级 DDS 调频（`CONFIG_XNU_DW_GPUFREQ_MAX_KHZ=850000` 临时锁在 `850 MHz`，计划在 Phase 2 温控/功耗优化后放开至 `950 MHz`）。

## 7. 控制中心音量条无法拖动（音频路由缺失，待 Step 4 解决）

- **现象**：实体电源键和音量键 HID Report 正常触发，但控制中心音量条拖动无响应。
- **根因**：不是 HID 按键故障，而是 `mediaserverd` 中没有任何可用的音频输出设备。iOS 16 `VirtualAudio.plugin` 要求 CoreAudio 侧提供包含 `"Speaker"`、`"Hawking"`、`"Codec"` 合约的用户态 `AudioServerPlugIn`（且需适配 MT6768 13 MHz 与 Apple 24 MHz CoreAudio 时基差异）。

## 8. `p33` 启动分区 64 MiB 体积红线

- **约束**：`merlinx` 的 `p33` 启动分区镜像 `boot.img` 必须 `<= 64 MiB`（当前固定为 `62.59 MiB`），且 Bootloader 拒绝 `fastboot boot`，每次测试必须刷入 `boot`。
- **做法**：CI 编出的原始 prelinked `kernel.macho` 约 `57.2 MiB`；打包进 FAT32 `boot.img` 前需剥离 `__LINKEDIT`（并按 4 KiB 对齐前移后续 `__PRELINK_*` 段偏移，清空 `LC_SYMTAB` / `LC_DYSYMTAB`），精简后约 `47.55 MiB`。
