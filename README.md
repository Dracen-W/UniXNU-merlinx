<p align="center">
  English | <a href="README.zh-CN.md">简体中文</a>
</p>

# UniXNU-merlinx (iOS 16.7.16 / `20H392`)

Status: [![macOS build](https://github.com/Dracen-W/UniXNU-merlinx/actions/workflows/macos.yml/badge.svg?branch=iOS)](https://github.com/Dracen-W/UniXNU-merlinx/actions/workflows/macos.yml) [![Roadmap](https://img.shields.io/badge/Roadmap-GitHub%20Project-2A5BD7?logo=github)](https://github.com/users/Dracen-W/projects/4)

UniXNU device repository for **Xiaomi Redmi Note 9 (`merlinx`, MediaTek MT6768 / Helio G85)** targeting **iPhone X (`iPhone10,6`, `d221ap`) iOS 16.7.16 (`20H392`, XNU `8796.141.3`, Darwin `22.6.0`)**.

> **Branches:** The default `iOS` branch tracks the active iOS 16.7.16 (`20H392`) port. Looking for the earlier iPadOS 17.7.11 (`21H461`) baseline? Switch to the [`ipados-stable-version`](https://github.com/Dracen-W/UniXNU-merlinx/tree/ipados-stable-version) branch.

## Honest Current Status (`20H392` on Real Hardware — Step 3c Complete)

| Subsystem | Status | Reality on Device |
| --- | --- | --- |
| Boot Chain (`uefi-merlinx` + `DarwinBoot`) | Verified (`4d3a665`) | Boots 8-core XNU `8796.141.3` from `p33` (`boot.img` must stay `<= 64 MiB`; bootloader rejects `fastboot boot`, flash via `fastboot flash boot`). |
| CPU (`AMP 6E+2P` + `PAN`) | Verified (`a237899`) | `__ARM_AMP__=1` 2-cluster scheduling (6×Cortex-A55 E-cores + 2×Cortex-A75 P-cores, ARMv8.2 non-PAC, 4 KiB pages), `armcpu-edge=1`, `armcpu-self-ipi=1` (0 IPI panics), native PAN enabled. |
| Memory / Jetsam | Verified (`4d932e5`) | **3 GiB RAM** (`owned_memory_size = 3 GiB` via `uefi-merlinx@4d3a665` + `4d932e5`) with `jetsam_memlimit_floor_mb=256`; 0 SpringBoard Resprings across 340 s+ runs. |
| Storage (`NativeEmmc`) | Verified (`5f489a0`) | 8-bit DDR eMMC 5.1, DMA ~41.2 MB/s; OS, SystemOS cryptex, and persistent Data mount cleanly; `IOSleep(1)` poll stall removed (`5f489a0`). |
| Display (`NativeLegacyDisplay` + OVL0) | Verified (`a237899`) | MT6768 OVL0 hardware double-buffering (`buf0=0x7d784000`, `buf1=0x7e140000`, Write-then-Wait `FME_CPL`) + `gpuWrote()` GPU fence sync (`sync=600 tmo=0`, `gpu_waits=436/600`). **Zero screen tearing**; Lock Screen, Home Screen, icon-zoom app animations, and App Switcher render cleanly. |
| GPU (`Mali-G52` + `MaliMetal`) | Verified (`a8efb46` / `763ffaa`) | `GPU_ID 0x74021000`, MT6768 `intpol` `INTID 308` IRQ wakeups (`5c802ca`), global display fence sync (`cd31fe9`/`a8efb46`), and `purgeHold` + `IOSurface` usecount + `shadow_splice` fixes (`d722306`/`f02d274`/`763ffaa`) yielding **0 Resprings**. |
| Touch (`FocalTechTouch-FT8719` + `MerlinxHidInput`) | Verified (`b7cd252`) | SPI0 firmware load (`stage 3/3 err 0`, `id8719 ver10`), live multi-touch (`FTS-HID`), and iPhone X bottom-edge Home Indicator / App Switcher gestures (`Touch Valid` + `FromEdgeTip` `0x800` hook). IRQ-pushed touch delivery planned in Step 4. |
| Power / DVFS (`UniXNU-MT6768-common/power/`) | Verified (Phase 1) | CPU/GPU/CCI DVFS with MT6358 PMIC VSRAM/VPROC tracking, boot full-speed hold (`DISP FRAME 1 + 15s`), and touch-down boost work on hardware. **Step 4 target**: GPU touch-boost currently caps at `586 MHz` instead of `850 MHz`; thermal/sleep tuning deferred to Phase 2. |
| USB Channel & Backlight | Planned (Step 4) | Mode A MUSB EP0 log/command channel works (`merlinx_usb_log.py`); bidirectional CDC-ECM / `usbmuxd` and panel backlight control are scheduled for Step 4. |
| Audio & Volume HUD (`UniXNU-MT6768-common/audio/` + `MerlinxAudio`) | Verified (Step 4c) | End-to-end speaker playback verified on hardware via MT6768 AFE DL1 + I2S3 (`0x0A09`, 48 kHz 16-bit) + Cirrus Logic CS35L41 B2 SmartPA (SPI3) and CoreAudio `AudioServerPlugIn`; Volume HUD, hardware buttons, and Control Center slider all work. 3.5 mm jack/mic pending. |
| Wi-Fi / Bluetooth / Battery / Cellular | Planned | Not implemented yet; upstream reference docs under `docs/` are intentionally retained for future phases. |

## Documentation Map

- **[Hardware & Compatibility Matrix (`docs/merlinx/hardware-compatibility.md`)](docs/merlinx/hardware-compatibility.md)** — Panel/touch variants (FT8719 vs Novatek), CS35L41 SmartPA & fallback, and generic MT6768 eMMC 5.1 compatibility.
- **[Status & Roadmap (`docs/merlinx/status-and-roadmap.md`)](docs/merlinx/status-and-roadmap.md)** — Hardware-verified milestones through Step 3c (`a237899`) and the Step 4 roadmap.
- **[iOS 16.7.16 Pitfalls & Pain Points (`docs/merlinx/ios16-pitfalls-and-pain-points.md`)](docs/merlinx/ios16-pitfalls-and-pain-points.md)** — Technical root causes recorded during `20H392` bring-up (datamigrator, Jetsam, eMMC stall, MT6358 rules, full-screen gestures, AMP `self-ipi`, OVL0 VBlank + GPU fence tearing, `shadow_splice` `SIGSEGV`, GPU DVFS `586 MHz` cap, audio contract).
- **[Legacy iPadOS 17.7.11 Bring-Up Archive (`docs/merlinx/bringup-quirks-and-pitfalls.md`)](docs/merlinx/bringup-quirks-and-pitfalls.md)** — Historical bring-up notes from the earlier iPadOS 17.7.11 (`21H461`) phase.
- **[Machine-Readable Porting Record (`porting.toml`)](porting.toml)** — Structured per-area record validated against upstream `UniXNU/UniXNU/scripts/porting-record.py`.

## Unified Configuration (`CONFIG_XNU_DW_*`)

Configuration uses a 3-layer Kconfig fragment hierarchy resolved by [`scripts/dw_config.py`](scripts/dw_config.py):

1. **SoC baseline**: `soc:configs/mt6768.config` (`UniXNU-MT6768-common`)
2. **Board general**: [`configs/merlinx_defconfig`](configs/merlinx_defconfig)
3. **OS final override**: [`configs/merlinx-iOS16.7.config`](configs/merlinx-iOS16.7.config) *(final precedence)*

Optional SMP debug patches are archived in [`patches/xnu/debug-patch/`](patches/xnu/debug-patch/) and excluded from default `patches/xnu/series`.

## Related UniXNU Repositories

Clone with `--recurse-submodules`. All UniXNU-related repositories for `merlinx`:

| Repository | Role | Docs Status |
| --- | --- | --- |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | Upstream UniXNU framework, build tools, OS profiles, shared ARM64 drivers (`ArmCpu`, `ArmDTPlatform`, `DarwinBoot`, `GopFramebuffer`, `XnuPrelink`, etc.) | Maintained upstream |
| [Dracen-W/UniXNU-merlinx](https://github.com/Dracen-W/UniXNU-merlinx) | Redmi Note 9 (`merlinx`) device repository (**this repo**) | **Up to date** |
| [Dracen-W/UniXNU-MT6768-common](https://github.com/Dracen-W/UniXNU-MT6768-common) | MT6768 SoC shared configs, `power/` DVFS core, platform support | **Up to date** |
| [Dracen-W/uefi-merlinx](https://github.com/Dracen-W/uefi-merlinx) | UEFI firmware (`Mu-Silicium` fork, 3 GiB RAM) and BootShim for `merlinx` | **Up to date** |
| [Dracen-W/NativeEmmc](https://github.com/Dracen-W/NativeEmmc) | Native eMMC 5.1 storage driver (`drivers/NativeEmmc`) | **Up to date** |
| [Dracen-W/Mali-G52](https://github.com/Dracen-W/Mali-G52) | Mali-G52 r1 MC2 kernel GPU driver (`drivers/MaliG52`) | **Up to date** |
| [Dracen-W/MaliMetal](https://github.com/Dracen-W/MaliMetal) | Mali-G52 userland Metal / `metal2vulkan` + PanVK stack (`drivers/MaliMetal`) | **Up to date** |
| [Dracen-W/FocalTechTouch-FT8719](https://github.com/Dracen-W/FocalTechTouch-FT8719) | FocalTech FT8719 SPI0 touch driver (`drivers/FocalTechTouch`) | **Up to date** |

## License

BSD-2-Clause-Patent. See [LICENSE](LICENSE).
