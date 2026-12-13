# UniXNU-merlinx 设备硬件与兼容矩阵

返回：[README.zh-CN.md](../../README.zh-CN.md) | [README.md](../../README.md) | [当前阶段与路线图](status-and-roadmap.md) | [显示与背光技术文档](display-and-backlight.md)

本文档记录 **Xiaomi Redmi Note 9（代号 `merlin` / `merlinx` / `merlinnfc`，MediaTek MT6768 / Helio G85）** 各核心硬件子系统的批次差异、通用驱动兼容性以及自查方法，便于判断不同批次设备在 iOS 16.7.16（`20H392`）上的可用状态。

## 1. 总览兼容矩阵

| 子系统 | 硬件 / 控制器 | 批次差异 | 当前兼容状态 | 备注 |
| --- | --- | --- | --- | --- |
| **SoC / CPU** | MediaTek MT6768 / MT6769Z（6×A55 + 2×A75） | 全系一致 | **通用支持** | `UniXNU-MT6768-common` 统一提供 AMP 大小核与 DVFS。 |
| **GPU** | ARM Mali-G52 r1 MC2（`0x74021000`） | 全系一致 | **通用支持** | `Mali-G52` + `MaliMetal` 真机验证 0 Respring。 |
| **内存（RAM）** | 3 GB / 4 GB / 6 GB LPDDR4X | 按版本不同 | **通用支持（当前映射 3 GiB）** | `uefi-merlinx` 与内核当前稳定开放 `3 GiB` 可用物理内存。 |
| **存储（eMMC）** | MT6768 MSDC0（`0x11230000`）+ eMMC 5.1 | 颗粒厂商不同（三星/海力士/镁光等） | **通用支持** | `NativeEmmc` 按标准 JEDEC eMMC 5.1 协议驱动，支持 HS200，不绑定颗粒厂商。 |
| **显示输出** | MT6768 OVL0 帧缓冲（`1080×2340`） | 面板厂不同（天马/华星/BOE 等） | **通用支持** | 复用 LK/UEFI 已点亮面板与 OVL0 硬件双缓冲，不依赖具体面板 IC。 |
| **背光控制（Backlight）** | MT6768 I2C0（`0x11007000`）+ KTD3136 / KTD3137 / LM3697 | 批次混用 KTD3136（`0x36`）/ KTD3137（`0x37`）/ LM3697（`0x36`） | **已真机验证** | 自动探测三种背光 IC，伪装 `AppleARMBacklight` 对接 iOS 16 `CoreBrightness` 11-bit 调光。 |
| **触控（Touch）** | SPI0 触控 IC | **存在硬件差异**：FocalTech FT8719 vs Novatek NT36672C | **仅 FT8719 已支持** | FT8719 已真机验证多点触控与全面屏手势；Novatek 模组可亮屏但暂无触摸驱动。 |
| **外放音频（Speaker）** | MT6768 AFE DL1 + I2S3 + Cirrus Logic CS35L41 B2（SPI3 `0x11013000`） | `merlin` 全系主扬声器均采用 CS35L41 | **已真机验证发声** | AFE 与 CoreAudio HAL 位于 `UniXNU-MT6768-common`；无 CS35L41 时自动安全降级不崩溃。 |
| **耳机 / 麦克风 / 无线** | MT6358 ADDA、Connsys Wi-Fi/BT、基带 | 全系一致 | **未支持（后续阶段）** | 3.5 mm 模拟通路、录音、Wi-Fi/BT 与蜂窝网络尚未适配。 |

## 2. 屏幕与触控模组差异（最关键的硬件区分点）

Redmi Note 9 在不同生产批次和地区版本中混用了多家液晶面板与触控 IC：

- **显示画面通用**：显示链路基于 UEFI GOP 移交的帧缓冲与 MT6768 OVL0 硬件双缓冲（Write-then-Wait `FME_CPL` + GPU fence 同步），无需在 XNU 内重新初始化 MIPI DSI 面板，因此不同面板厂商的屏幕均可正常点亮并无撕裂渲染。
- **触控驱动依赖具体 IC**：
  - **FocalTech FT8719（SPI0）**：**完全支持**。由 `FocalTechTouch-FT8719` 负责 SPI0 固件加载与多点报点，`MerlinxHidInput` 补齐全面屏底部手势。
  - **Novatek NT36672C（SPI0）及其他非 FT8719 模组**：**暂不支持**。系统可正常启动进入桌面，但触摸无响应；若未检测到 FT8719，触控探测会安全退出，不会导致内核崩溃。

## 3. 音频功放（SmartPA）与架构分层

- **硬件一致性**：`merlin` / `merlinx` / `merlinnfc` 均使用单颗 **Cirrus Logic CS35L41（Rev B2）** 作为底部扬声器智能功放，控制总线挂在 **MT6768 SPI3（`0x11013000`）**，复位引脚为 **GPIO 79**，音频数据由 **MT6768 AFE DL1 DMA → I2S3（GPIO 36..38 mode 2）** 以标准 AFE 时钟模式（`AFE_I2S_CON3 = 0x0A09`、48 kHz 16-bit 立体声、SCLK = 1.536 MHz）送入，内部升压配置为 `1000 nH / 15 µF / 4500 mA`。
- **SoC 与板级拆层**：
  - `UniXNU-MT6768-common` 承载与主板无关的 **MT6768 AFE 驱动（`audio/mt6768_afe.c`）**、共享内存 DMA 环 ABI（`include/mt6768_audio/mt6768_audio_abi.h`）以及通用 **CoreAudio `AudioServerPlugIn`（`audio/hal/mt6768_audio_plugin.c`）**，可供其他 MT6768 机型直接复用。
  - `UniXNU-merlinx/package/MerlinxAudio.cpp` 保留板级 `IOService` 桥接与 CS35L41 SPI3 驱动。
- **安全降级机制**：驱动会在首次播放时读取 CS35L41 `DEVID`（`0x00035A40`）。若主板未焊接 CS35L41、功放损坏或通过内核启动参数 `merlinx-audio=0` 手动关闭硬件音频，CoreAudio HAL 仍正常在线，音量键、音量 HUD 与控制中心滑块保持可用，不会触发内核 panic 或 `mediaserverd` 崩溃。

## 4. eMMC 存储驱动通用性

`NativeEmmc` 直接驱动 **MT6768 MSDC0（`0x11230000`）** 控制器并遵循标准 **JEDEC eMMC 5.1** 规范：

- **颗粒厂商无关**：无论是三星、SK 海力士、镁光、闪迪还是其他符合 eMMC 5.1 标准的存储颗粒，均可正常识别并运行在 **HS200** 模式（或自动兼容低速时序）。
- **容量与分区要求**：64 GB 与 128 GB 版本均通用，仅要求设备保留 `p33` 启动分区约定，且刷入 `boot` 分区的 `boot.img` 大小不超过 `64 MiB`（`merlinx` Bootloader 拒绝 `fastboot boot`，需使用 `fastboot flash boot`）。

## 5. 如何自查本机硬件版本

在 Android（需 root / ADB shell）或 TWRP 终端中执行以下命令即可确认当前机器的屏幕触控、功放与 eMMC 信息：

```sh
# 1. 查看面板与触控方案（关注 ft8719 / nt36672c 等关键字）
cat /proc/cmdline | tr ' ' '\n' | grep -iE 'lcm|panel|touch|fts|nt36'

# 2. 查看 SPI 触控与音频功放驱动挂载记录
dmesg | grep -iE 'ft8719|focaltech|nt36|cs35l41' | head -n 30

# 3. 查看 eMMC 颗粒型号与容量
cat /sys/block/mmcblk0/device/name /sys/block/mmcblk0/device/manfid
```
