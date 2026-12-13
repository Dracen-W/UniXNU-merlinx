# MT6768 / merlinx 显示管线与背光驱动技术文档

返回：[README.zh-CN.md](../../README.zh-CN.md) | [硬件与兼容矩阵](hardware-compatibility.md) | [当前阶段与路线图](status-and-roadmap.md)

本文档汇总 **Xiaomi Redmi Note 9（`merlin` / `merlinx`，MediaTek MT6768 / Helio G85）** 在 UniXNU iOS 16.7.16（`20H392`）上的显示输出、硬件双缓冲与背光控制实现，并提炼出已真机验证的寄存器语义、硬件行为与设备树参考，便于后续向 **主线 Linux MT6768 移植项目** 贡献代码。

## 1. 整体架构与分层

```text
iOS QuartzCore / backboardd / CoreBrightness
  ├── 显示合成 → NativeLegacyDisplay (MerlinxLegacyDisplay.cpp)
  │                └── MT6768 DISP_OVL0 (0x1400B000) 硬件双缓冲 + FME_CPL VBlank 同步
  │                     └── LK/UEFI 已点亮的 MIPI DSI0 6.53" 1080×2340@60Hz 面板
  └── 亮度控制 → AppleARMBacklight 伪装服务 (MerlinxBacklight.cpp)
                   └── MT6768 I2C0 PIO/FIFO (UniXNU-MT6768-common: i2c/mt6768_i2c.c)
                        └── Kinetic KTD3136 (0x36) / KTD3137 (0x37) / TI LM3697 (0x36)
```

- **SoC 通用层（`UniXNU-MT6768-common`）**：`i2c/mt6768_i2c.c` 与 `include/mt6768_i2c/mt6768_i2c.h` 实现无 OS 依赖的 MT6768 I2C v2 PIO/FIFO 核心驱动，支持保留 Bootloader 时序或按 100/400 kHz 重算。
- **板级适配层（`UniXNU-merlinx`）**：
  - `package/MerlinxLegacyDisplay.cpp`：接管 UEFI GOP 显存，校正 `DISP_OVL0` 前景层扫描地址并实现双缓冲翻页与首帧 DVFS 通知。
  - `package/MerlinxBacklight.cpp`：自动探测 `i2c0@11007000` 上的背光 IC，通过 `AppleARMBacklight` 类伪装对接 `CoreBrightness`。

## 2. MT6768 `DISP_OVL0` 显示管线与硬件双缓冲

### 2.1 物理地址与显存布局（真机实测）

| 资源 | 物理地址 / 大小 | 说明 |
| --- | --- | --- |
| `DISPSYS` MMIO 基址 | `0x14000000`（`0x20000`） | 包含 OVL0、OVL0_2L 等显示引擎 |
| `DISP_OVL0` 偏移 | `+0x0000B000`（`0x1400B000`） | 主叠加层引擎 |
| `DISP_OVL0_2L` 偏移 | `+0x0000C000`（`0x1400C000`） | 2-Layer 辅助引擎（本机 `SRC=0x0` 未使用） |
| MBLOCK FB 保留区 | `0x7CDB0000`（`0x02250000` / 34.3 MiB） | LK/UEFI 保留显存区 |
| UEFI GOP 初始基址 | `0x7D6B0020`（`1088×2340×4 = 0x9B6400`） | 与实际前景层存在 199 行偏移 |
| OVL0 L0 背景层 PA | `0x7CDB0000`（`con=0x21ff`） | LK 遗留开机 Logo 层，初始化时清黑 |
| OVL0 L3 前景层双缓冲 | `buf0 = 0x7D784000` / `buf1 = 0x7E140000` | `1080×2340`、`pitch = 0x10E0`（4320 B） |

### 2.2 关键寄存器与已验证硬件语义

| 寄存器 | 偏移 | 真机实测值 / 语义 |
| --- | --- | --- |
| `OVL_STA` | `0x000` | 运行状态 |
| `OVL_INTEN` | `0x004` | 中断使能；bit 1 = `FME_CPL`（帧扫描完成 / VBlank） |
| `OVL_INTSTA` | `0x008` | **W0C（写 0 清零）**，与主线 Linux `mtk_disp_ovl.c` `writel(0)` 一致 |
| `OVL_EN` | `0x00C` | `0x1`（启用 Shadow Register 模式，写图层地址在下个 SOF 原子生效） |
| `OVL_DATAPATH_CON` | `0x024` | `0x81000001` |
| `OVL_SRC_CON` | `0x02C` | `0x9`（同时使能 L0 与 L3；**不可直接关闭 L3**，否则黑屏） |
| `OVL_L0_CON/SIZE/OFF/PITCH/ADDR` | `0x030/0x038/0x03C/0x044/0xF40` | L0 背景层 |
| `OVL_L3_CON/SIZE/OFF/PITCH/ADDR` | `0x090/0x098/0x09C/0x0A4/0xFA0` | L3 实际前景扫描层；`SIZE = 0x09240438`（2340×1080） |
| `OVL_DATAPATH_EXT_CON` | `0x324` | `0x0` |

### 2.3 双缓冲翻页关键经验（避坑记录）

1. **必须等 `FME_CPL`（bit 1），不能等 `REG_CMT`（bit 0）**：MT6768 OVL0 上 `REG_CMT` 常驻或写入即触发，若以 bit 0 判完成会导致 `wait=0us`，CPU 在面板尚未扫完前覆盖前缓冲从而产生撕裂。
2. **Write-then-Wait（先写影子寄存器再等 `FME_CPL`）**：由于 `OVL_EN=0x1` 开启了影子寄存器模式，先清 `OVL_INTSTA`、写入目标 `OVL_L3_ADDR`，再轮询等待 `FME_CPL`（实测稳定 1–3 ms、0 超时，`sync=300 tmo=0`），可保证在下一个 SOF 原子切换且永不漏过短 VBlank 窗口。
3. **首帧上屏通知**：当 `AppleARMBacklight` 启用后，`backboardd` 会直接渲染真实 IOSurface 走 `native_legacy_transfer_observed()` 而不触发空帧路径；必须在首次成功拷贝真实帧时置 `native_legacy_frame_count = 1` 并触发一次性 `merlinx_dvfs_notify_display_ready()`，才能同时停止引导阶段 Framebuffer 文字覆盖并解除 DVFS 启动锁频。

## 3. 背光控制与 MT6768 `I2C0`

### 3.1 `I2C0` 硬件参数（真机实测）

- **控制器基址**：`i2c0@11007000`（长度 `0x1000`），时钟门控位于 `INFRACFG_AO@10001000`（`MODULE_SW_CG_0_CLR = 0x84`，I2C0 位 bit 11，APB DMA 位 bit 18）。
- **Bootloader 保留时序**：实测 `TIMING = 0x0418`、`CLOCK_DIV = 0x4`，`mt6768_i2c_init(..., preserve_boot_timing=true)` 直接沿用即可在 0 错误率下读写背光 IC。

### 3.2 背光 IC 识别与寄存器映射

Redmi Note 9（`merlin` / `merlinx`）不同批次可能焊接 **Kinetic KTD3136（`0x36`）**、**Kinetic KTD3137（`0x37`）** 或 **TI LM3697（`0x36`）**。实测本机为 **KTD3136 @ `0x36`**（`DEV_ID = 0x18`，`MODE = 0xA9`，`CONTROL = 0x6E`，`PWM = 0x1F`，`STATUS = 0x00`，初始亮度 `0x7FF`）。

- **探测顺序**：先读 `0x37` 的 reg `0x00`，再读 `0x36` 的 reg `0x00`；若返回 `0x12` / `0x18` / `0x19` 则按 **KTD3136/KTD3137**（寄存器映射完全一致）驱动，否则若 `0x36` 应答则回退 **TI LM3697**。
- **KTD3136 / KTD3137 关键寄存器**（11-bit 亮度 `0..2047`）：
  - `0x00` `DEV_ID`：`0x18`（KTD3136）/ `0x12`/`0x19`（KTD3137）
  - `0x02` `MODE`：bit 0 = `BL_EN`（亮度归 0 时清 0 关背光，非 0 时恢复 Bootloader 原值 `| 0x01`）
  - `0x04` `RATIO_LSB`：bits `[2:0]` = `level & 0x7`
  - `0x05` `RATIO_MSB`：bits `[7:0]` = `(level >> 3) & 0xFF`（写入 MSB 触发锁存）
- **TI LM3697 关键寄存器**（11-bit 亮度 `0..2047`）：
  - `0x00` `REV`、`0x20/0x21` `CTRL_A_LSB/MSB`、`0x22/0x23` `CTRL_B_LSB/MSB`、`0x24` `CTRL_ENABLE`（按 Bootloader 原有 bank 掩码开关）

### 3.3 iOS 16 `CoreBrightness` 对接契约

对照上游 `UniXNU-sheng`，iOS 16 / iPadOS 17 的 `CoreBrightness`（运行于 `backboardd`）仅需极简 IOKit 契约：
1. 复制服务 vtable 并将 `getMetaClass`（slot 7）伪装为 `AppleARMBacklight`（不能直接注册同名类，否则与 `AppleARMPlatform` 冲突 panic）。
2. 设置 `NativeSandboxGrantProcess = "backboardd"`（配合 `zzwb-native-sandbox-grant-set-properties.patch` 放行 `FadePeriod` 属性写入）与 `backlight-control = true`。
3. `IODisplayParameters` **仅发布 `brightness = { min: 0, max: 2047, value: v }`**，并在 `setProperties()` 内同步更新；**不要**注册面向新版 iOS 的 `backlight-marketing-table` / `backlight-calibration-parameters` / `force-brightness-control` 等扩展标定属性，否则 `CoreBrightness` 在松开亮度滑块提交时会触发 `backboardd` `SIGABRT`。
4. 硬件写入与 16 ms 渐变（`FadePeriod` 16.16 定点秒）通过独立 `IOWorkLoop` + `IOTimerEventSource` 异步执行，避免阻塞 `backboardd` 主线程。

### 3.4 启动参数开关

| 启动参数 | 默认值 | 说明 |
| --- | --- | --- |
| `merlinx-dblbuf=0` | `1` | 关闭 OVL0 硬件双缓冲，回退单缓冲 |
| `merlinx-bl=0` | `1` | 完全禁用背光驱动 |
| `backlight-control=0` | `1` | 仅初始化 I2C 探测，不向 `CoreBrightness` 暴露控制权 |

## 4. 主线 Linux（MT6768 / `merlin`）贡献对照参考

若将本机显示与背光支持整理并贡献给主线 Linux（`mediatek-drm` + `backlight` + `arm64/boot/dts/mediatek/mt6768-xiaomi-merlin.dts`），可直接复用以下已验证结论：

1. **背光驱动与 DTS**：
   - 本机 `i2c0@11007000` 挂载 **Kinetic KTD3136（`0x36`）**（部分批次为 `ktd3137@37` 或 `ti,lm3697@36`）。
   - 主线 Linux 已有 `drivers/video/backlight/lm3697-bl.c`（TI LM3697）与 `drivers/video/backlight/ktz8866.c`（同厂 Kinetic 系列参考）；对于 **KTD3136 / KTD3137**，可在 `drivers/video/backlight/` 提交极简 I2C 驱动（复用 reg `0x00`/`0x02`/`0x04`/`0x05` 11-bit 协议，兼容列表 `kinetic,ktd3136`、`kinetic,ktd3137`），或与 `merlin` DTS 绑定如下：
   ```dts
   &i2c0 {
       status = "okay";
       clock-frequency = <400000>;

       backlight: backlight@36 {
           compatible = "kinetic,ktd3136";
           reg = <0x36>;
           max-brightness = <2047>;
           default-brightness = <1024>;
       };
   };
   ```
2. **`mediatek-drm` / `DISP_OVL0` 核对要点**：
   - `DISP_OVL0` 基址 `0x1400B000`、`DISP_OVL0_2L` 基址 `0x1400C000`，`OVL_INTSTA` 确认是标准 MediaTek W0C 语义，与主线 `drivers/gpu/drm/mediatek/mtk_disp_ovl.c` 一致。
   - 若在主线 Linux 启用 `simple-framebuffer` 过渡到 `mediatek-drm`，注意 LK 在 `0x7CDB0000` 留有 L0 开机 Logo 层、在 `0x7D784000` 放 L3 活动层（`1080×2340`，`stride = 4320`），DTS 中 `framebuffer` 节点的 `reg` 与 `stride` 应以实际活动层为准。
3. **触控联动（FT8719）**：
   - 屏幕与触控模组共用 MIPI 面板复位/供电域，主线 Linux 中 `panel` 驱动与 `focaltech,ft8719`（SPI0，IRQ=GPIO1，RST=GPIO92）需保持供电/复位时序一致，避免面板下电拉死触控。
