<p align="center">
  English | <a href="README.zh-CN.md">简体中文</a>
</p>

# UniXNU-merlinx (iOS 16.7.16 / `20H392`)

Status: [![macOS build](https://github.com/Dracen-W/UniXNU-merlinx/actions/workflows/macos.yml/badge.svg?branch=iOS)](https://github.com/Dracen-W/UniXNU-merlinx/actions/workflows/macos.yml) [![Roadmap](https://img.shields.io/badge/Roadmap-GitHub%20Project-2A5BD7?logo=github)](https://github.com/users/Dracen-W/projects/4)

UniXNU device repository for **Xiaomi Redmi Note 9 (`merlinx`, MediaTek MT6768 / Helio G85)** targeting **iPhone X (`iPhone10,6`, `d221ap`) iOS 16.7.16 (`20H392`, XNU `8796.141.3`, Darwin `22.6.0`)**.

> **Branches:** The default `iOS` branch tracks the active iOS 16.7.16 (`20H392`) port. Looking for the earlier iPadOS 17.7.11 (`21H461`) baseline? Switch to the [`ipados-stable-version`](https://github.com/Dracen-W/UniXNU-merlinx/tree/ipados-stable-version) branch.
>
> **Documentation Scope:** Documentation in **`UniXNU-merlinx` (this repository)** is kept up to date. Documentation in companion/submodule repositories (`UniXNU-MT6768-common`, `NativeEmmc`, `Mali-G52`, `MaliMetal`, `FocalTechTouch-FT8719`, `uefi-merlinx`) is **pending update** and will be refreshed in a later pass.

## Honest Current Status (`20H392` on Real Hardware)

| Subsystem | Status | Reality on Device |
| --- | --- | --- |
| Boot Chain (`uefi-merlinx` + `DarwinBoot`) | Verified | Boots 8-core XNU `8796.141.3` from `p33` (`boot.img` must stay `<= 64 MiB`; bootloader rejects `fastboot boot`, flash via `fastboot flash boot`). |
| CPU (`SMP` + `PAN`) | Verified | `smp=1 cpus=8` (6×A55 + 2×A75, ARMv8.2 non-PAC, 4 KiB pages), native PAN enabled. XNU AMP 2-cluster scheduling (`__ARM_AMP__`) not enabled yet. |
| Storage (`NativeEmmc`) | Verified | 8-bit DDR eMMC 5.1, DMA ~41.2 MB/s; OS, SystemOS cryptex, and persistent Data mount cleanly. Commit `e48b9e2` removes the `IOSleep(1)` poll stall that regressed boot time in the initial Phase 1 DVFS build (`99d4fed`). |
| Memory / Jetsam | Verified | `owned_memory_size = 1792 MiB` with `jetsam_memlimit_floor_mb=256`; `mediaserverd` and core daemons stay alive without Jetsam kill storms (verified on `20638e5` / `a863273`). |
| Display (`NativeLegacyDisplay`) | Verified | MT6768 OVL0 scanout aligned (1080×2340); Lock Screen, Home Screen, and apps render. App UI still shows intermittent stutter (targeted in Step 3). |
| GPU (`Mali-G52` + `MaliMetal`) | Verified (partial) | `GPU_ID 0x74021000`, `M1/M2` ABI verified, GPU compositing active on iOS 16; frame pacing and Mali Job IRQ polarity (`intpol`) tuning remain in Step 3. |
| Touch (`FocalTechTouch-FT8719` + `MerlinxHidInput`) | Testing (`b7cd252`) | SPI0 firmware load (`stage 3/3 err 0`) and basic taps/swipes work; iPhone X bottom-edge Home Indicator / App Switcher gesture fix (`Touch Valid` + `FromEdgeTip` hook) landed in `b7cd252` and is under hardware testing. |
| Power / DVFS (`UniXNU-MT6768-common/power/`) | Testing (`e48b9e2`) | Phase 1 CPU/GPU/eMMC DVFS with MT6358 PMIC VSRAM/VPROC tracking works on hardware (`99d4fed`); `e48b9e2` holds full speed until `DISP FRAME 1 + 15s` and wires touch-down boost. Thermal/efficiency tuning is deferred to Phase 2. |
| Audio & Volume HUD | Pending | Power/volume HID keys work, but Control Center volume slider is immobile because no CoreAudio output route (`Speaker`/`Hawking`/`Codec`) is exposed to `mediaserverd` yet. |
| Wi-Fi / Bluetooth / Battery / Cellular | Pending | Not implemented yet; upstream reference docs under `docs/` are intentionally retained for these future phases. |

## Documentation Map

Documents are split by scope to keep history and active work separate:

- **[Status & Roadmap (`docs/merlinx/status-and-roadmap.md`)](docs/merlinx/status-and-roadmap.md)** — Detailed hardware verification milestones by commit (`a863273` / `99d4fed` / `e48b9e2` / `b7cd252`), 4-step active roadmap, and submodule doc sync queue.
- **[iOS 16.7.16 Pitfalls & Pain Points (`docs/merlinx/ios16-pitfalls-and-pain-points.md`)](docs/merlinx/ios16-pitfalls-and-pain-points.md)** — Technical root causes and constraints recorded during the `20H392` bring-up (datamigrator, Jetsam, DVFS/MT6358, eMMC stall, full-screen gestures, UI stutter, audio contract).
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
| [Dracen-W/UniXNU-MT6768-common](https://github.com/Dracen-W/UniXNU-MT6768-common) | MT6768 SoC shared configs, `power/` DVFS core, platform support | Pending update |
| [Dracen-W/uefi-merlinx](https://github.com/Dracen-W/uefi-merlinx) | UEFI firmware (`Mu-Silicium` fork) and BootShim for `merlinx` | Pending update |
| [Dracen-W/NativeEmmc](https://github.com/Dracen-W/NativeEmmc) | Native eMMC 5.1 storage driver (`drivers/NativeEmmc`) | Pending update |
| [Dracen-W/Mali-G52](https://github.com/Dracen-W/Mali-G52) | Mali-G52 r1 MC2 kernel GPU driver (`drivers/MaliG52`) | Pending update |
| [Dracen-W/MaliMetal](https://github.com/Dracen-W/MaliMetal) | Userland Metal / `metal2vulkan` frontend for Mali-G52 (`drivers/MaliMetal`) | Pending update |
| [Dracen-W/FocalTechTouch-FT8719](https://github.com/Dracen-W/FocalTechTouch-FT8719) | FocalTech FT8719 SPI0 touch driver (`drivers/FocalTechTouch`) | Pending update |

## License

BSD-2-Clause-Patent — see [LICENSE](LICENSE).
