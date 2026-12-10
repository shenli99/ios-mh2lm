# ios-mh2lm

Apple iOS 16.7.16 userland on the **LG G8X ThinQ** (`mh2lm`, Qualcomm SM8150 / Snapdragon 855), using an XNU-8796 kernel and the iPhone X / D22AP identity. This port builds on [ios-guacamole](https://github.com/wochgn/ios-guacamole) and [ios-sweet](https://github.com/dipa-studio/ios-sweet); their board parameters and boot commands are not MH2LM instructions.

As of **2026-12-09**, the latest hardware-verified baseline is **`0238` (`full-source`, `mode7 / PV`, `qupv3` ADT, `D1–D4` 100% closed + `4.75 GiB` RAM verified)**. The entire **Clock/RPMh plan (`C0`–`C9`)**, **Platform Power & Core Subsystems plan (Track L2 / P / S / Q / G + Layer-3 `PSCI-2b`)**, and **Display Performance & Power track (`D1–D4`)** are **100% real-silicon closed**: all 8/8 Kryo 485 cores (including `cpu 0`) enter true `C4 rail-pc` (`0x40000004`) and cluster `D1+C4` (`0x41000014`) power-collapse with always-on QTimer Frame 0 broadcast wakeup (`96.0%` of idle time in C4), touch runs over 400 kHz hardware QUPv3/GPI DMA I²C with deep-sleep parking, USB supports full hot-replug & 100/500 mA/wall-charger ICL, UFS runs UFSHCI 3.0 Auto-Hibernate8, and display delivers full MDSS Core GDSC collapse & cold rebuild, 60 Hz hardware A/B page-flip (`PP0_TX_DONE` IRQ fence), **100% zero-copy `IOSurface` direct scanout** (`0 B` CPU copy, `512 us` `CleanPoC`), **per-frame `CTL_START` kickoff** (`autorefresh=0`, zero static DRAM/DSI traffic), and lock-free panic-screen restoration (`0x9d200000` + `autorefresh=0x80000001`). Hardware-verified RAM expansion to **`4.75 GiB` (`0x130000000`, 311,296 × 16 KiB pages)** inside the contiguous 5 GiB `bank2+bank3` window (`0xC0000000–0x200000000`) also booted cleanly with zero errors.

[中文说明](README.zh-CN.md) · [Current status](docs/STATUS.md) · [Documentation](docs/README.md) · [Active handoff](NOTES.md) · [Build guide](docs/BUILD-GUIDE.md)

## What works

| Area | Current state |
|---|---|
| Boot, CPU & PSCI PM | LG ABL → Mu-Silicium UEFI → UniXNU / DarwinBoot → XNU (16 KiB pages, 8 cores; standard 3 GiB ADT & verified **`4.75 GiB` / `0x130000000`** window inside contiguous 5 GiB `bank2+bank3`). Full **`PSCI-2b`** idle PM: 8/8 cores (`cpu 0..7`) enter true `C4 rail-pc (0x40000004)` & Cluster `D1+C4 (0x41000014)` power-collapse with warm-boot GICv3/timer resume + always-on MMIO QTimer Frame 0 (`0x17c21000`, GIC SPI 8 / INTID 40) broadcast wakeup (`96.0%` idle time in C4; `81.5%` wall-clock C4 during display sleep) |
| Userland | iPhone X iOS 16.7.16 (20H392): `launchd`, `backboardd`, `SpringBoard`, lock/home screens, and stock apps on writable UFS/HFS+ root (`userdata`) |
| Display & Panel PM | R66456 (`PV`) 1080×2340 OLED panel (1125×2436 hardware crop); `SweetMDSS` full `VIG0→LM0→PP0→INTF1` cold rebuild + Layer-1 real screen-off (`MDSS Core GDSC 0x3000` collapse `PWR_ON=0`, `disp_cc_pll1` STANDBY, display ARC lower, `C8-05/06` Apps RSC SLEEP/WAKE TCS); **`D1–D4` 100% closed**: 60 Hz hardware A/B flip (`PP0_TX_DONE` IRQ + `SwapWait`), **100% zero-copy `IOSurface` direct scanout** (early 2-slot `<4 GiB` pool, `0 B` CPU copy, `512 us` `CleanPoC`), **per-frame `CTL_START` kickoff** (`autorefresh=0`, 0 static DRAM/DSI traffic), and lock-free panic-screen restoration |
| Clocks, RPMh, PDC, SMMU | Single-writer `IOQcomClockProvider`, `IOQcomGCC`, `IOQcomDispCC`, `IOQcomRPMhCC`, dual `IOQcomRSCChannel` executors (`DRV2`/`INTID 37` + `DRV0`/`INTID 161`), VRM/ARC/BCM; **`IOQcomPDC`** (126-pin table + 72-GPIO/USB3 LFPS wakeup claims for SPMI/TLMM/DWC3); multi-instance **`IOQcomSMMU`** (`apps-smmu 0x15000000` 4K Stage-1 + clock-gate-safe `gpu-smmu 0x02ca0000`); standard **`IOQcomRTC`** (PM8150 hardware RTC) |
| Touch, QUPv3 & GPI DMA | Three-layer ADT `IOService` stack (`IOQcomQUPv3 → IOQcomGeniI2C → SweetSynapticsTCM`) over 400 kHz hardware GPI DMA (`IOQcomGPIDMA`, dual SID `0x07b6`/`0x07a3`), zero CPU bit-bang, Synaptics deep-sleep + GPI/SMMU/clock parking on screen-off, hardware keys via `SweetSpmiInterruptMux` |
| USB, UFS & Battery | **`IOQcomDWC3`** with dual-PHY `SUSPHY` auto-suspend, VBUS↔QSCRATCH sync, full hot-replug re-enumeration (`DEPCMD_ENDTRANSFER` + PHY guard), and USB enumeration current reporting; **`IOQcomUFSHCI`** UFSHCI 3.0 hardware Auto-Hibernate8 (`AHIT=150 ms`); PM8150B SMB5 charging (`runtime3` + active 100/500 mA USB51 ICL + automatic wall-charger `HW_AUTO` fast charge + IRQ coalescing) |
| Logs & shutdown | USB CDC-ACM live console, persistent UFS log ring, differential scrolling early `fbcon`, PSCI shutdown/restart |

## Remaining work

- **Completed Display Performance & Power Track (`D1–D4`, 100% real-silicon closed at `0238`)** (see [Display Plan](docs/FRAMEBUFFER-PANEL-PLAN.md)):
  - **D1 (`0235`)**: Hardware A/B double-buffer page-flip + `PP0_TX_DONE` IRQ completion + native 60 Hz + bounded `SwapWait` (`1,295/1,295` flips, `0%` coalesced, `8 us` pending-first, 3/3 L1-3 cold wakes incl. Buffer B).
  - **D2 / D2b (`0236` / `0237`)**: Early-boot 2-slot `<4 GiB` contiguous `SweetSurface` pool + zero-copy direct `IOSurface` scanout (`953/953` = `100%` zero-copy, `0 B` CPU copy, `512 us` `CleanPoC_DcacheRegion`, L1-3 wake directly onto `id=2/3`).
  - **D3 (`0237`)**: Per-frame command-mode kickoff (`INTF1 autorefresh=0`, `951/951` `CTL_START` kicks, `0` fallbacks, `0` static DRAM/DSI traffic across 2+ min idle at `59.95 Hz` RD_PTR, auto re-entry after L1-3 wake).
  - **D4 (`0238`)**: Lock-free panic-screen display restore (`0x9d200000` + `stride=4320` + `autorefresh=0x80000001`, 0 MMIO writes when screen OFF) + 60 Hz default cleanup; also verified **`4.75 GiB` (`0x130000000`, 311,296 × 16 KiB pages)** RAM window (`0` errors).
- **Active Next Major Plan — Unified `IOQcomUFS` + Heterogeneous IPC Stack & PIL Bring-Up** (see [Hetero IPC & UFS Plan](docs/HETERO-IPC-AND-UFS-PLAN.md), starting with **`U0`**):
  - **Track U (`U0–U4`)**: Unify `IOQcomUFSHCI` + `sweet_ufs.c` into standard ADT `IOQcomUFS` (`IOBlockStorageDevice`-style interface), fix `CAP.AUTOH8` & `MNTK_SSD`, probe UniPro gear, add multi-LUN GPT (LUN 4 `modem_a`/`dsp_a` + LUN 5 `modemst1/2`/`fsg`/`fsc`) with default read-only + `boot-arg` write whitelist (`ufsrwparts=`), wire GIC SPI 265 IRQ + WCOMB descriptors, and scale to `QD=32` + direct scatter-gather PRDT.
  - **Track H (`H0–H5`)**: Clean modular ADT `IOService` stack — `IOQcomSCM` (SMC64) → `IOQcomTcsrMutex` + `IOQcomSMEM` → `IOQcomAPCS` + `IOQcomQMP` (`SPI 389`) → IRQ-driven `IOQcomSMP2P` (with mandatory `DSP_STOP → STOP_ACK` fence) → IRQ-driven `IOQcomGLINK` → `IOQcomQRTR` + `IOQcomQMI`.
  - **Track P (`P0–P4`)**: `IOQcomPIL` (strict LG G8X `+18 MiB` shifted carve-outs, reading signed firmware directly from UFS LUN 4) → first live subsystem bring-up **ADSP (PAS 1)** → **RMTFS / TFTP / PD-Mapper** → **MPSS (PAS 4)** + QMI `DMS` proof.
- **Not yet implemented**: GPU (Adreno 640 / GMU) rendering, Wi-Fi, Bluetooth, cellular, audio, and camera drivers. Setup/activation and security policies use bring-up configuration; permissive AMFI and AppleKeyStore stubs do not provide stock iOS data protection. Known issues are tracked in [BUGS](docs/BUGS.md).

## Build and test

Kernel builds run on **CircleCI** ([circleci.yml](.github/workflows/circleci.yml), `machine_config=MH2LM`, `kernel_config=DEVELOPMENT`). Local validation includes ARM64 Mach-O cross-compile, ASan/UBSan + mutation test suites under `tools/tests/`, and `require_marker` checks. All hardware testing uses `fastboot boot` (never `fastboot flash`). See the [build guide](docs/BUILD-GUIDE.md).

## Repository layout

| Path | Purpose |
|---|---|
| `dxb/xnu/`, [XNU notes](xnu/README.md) | Full XNU kernel source on `full-source` (MH2LM drivers under `iokit/Kernel/arm/` and `bsd/dev/`) |
| `tools/`, `tools/tests/` | ADT generation, artifact/image checks, log decoder, and ASan/UBSan + mutation suites |
| `docs/`, `docs/clock-plan/`, `NOTES.md` | Active & archived engineering plans, `STATUS.md`, and handoff records |
| `shim/`, [GUACAMOLE.md](GUACAMOLE.md) | Inherited boot/hardware reference (not active MH2LM instructions) |

Device dumps, backups, serial numbers, Apple firmware/root images, and generated kernels/buildtrees are excluded from git. iOS itself is not distributed here. Thanks to Apple's open-source projects, BearSSL, blacktop/darwin-xnu-build, UniXNU, Mu-Silicium, ios-guacamole, ios-sweet, and LG/Qualcomm's published hardware sources.
