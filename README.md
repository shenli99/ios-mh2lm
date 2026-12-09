# ios-mh2lm

Apple iOS 16.7.16 userland on the **LG G8X ThinQ** (`mh2lm`, Qualcomm SM8150 / Snapdragon 855), using an XNU-8796 kernel and the iPhone X / D22AP identity. This port builds on [ios-guacamole](https://github.com/wochgn/ios-guacamole) and [ios-sweet](https://github.com/dipa-studio/ios-sweet); their board parameters and boot commands are not MH2LM instructions.

As of **2026-12-09**, the latest hardware-verified baseline is **`0235` (`full-source`, `mode7 / PV`, `qupv3` ADT, D1 60 Hz hardware A/B page-flip)**. The entire **Clock/RPMh plan (`C0`–`C9`)** and the **Platform Power & Core Subsystems plan (Track L2 / P / S / Q / G + Layer-3 `PSCI-2b`)** are **100% real-silicon closed**: all 8/8 Kryo 485 cores (including `cpu 0`) enter true `C4 rail-pc` (`0x40000004`) and cluster `D1+C4` (`0x41000014`) power-collapse with always-on QTimer Frame 0 broadcast wakeup (`96.0%` of idle time in C4), touch runs over 400 kHz hardware QUPv3/GPI DMA I²C with deep-sleep parking, USB supports full hot-replug & 100/500 mA/wall-charger ICL, UFS runs UFSHCI 3.0 Auto-Hibernate8, and display performs full MDSS Core GDSC collapse & cold rebuild plus 60 Hz hardware A/B double-buffered page-flip (`PP0_TX_DONE` IRQ fence, `0%` frame coalescing, `8 us` pending latency).

[中文说明](README.zh-CN.md) · [Current status](docs/STATUS.md) · [Documentation](docs/README.md) · [Active handoff](NOTES.md) · [Build guide](docs/BUILD-GUIDE.md)

## What works

| Area | Current state |
|---|---|
| Boot, CPU & PSCI PM | LG ABL → Mu-Silicium UEFI → UniXNU / DarwinBoot → XNU (16 KiB pages, 8 cores, 3 GiB window). Full **`PSCI-2b`** idle PM: 8/8 cores (`cpu 0..7`) enter true `C4 rail-pc (0x40000004)` & Cluster `D1+C4 (0x41000014)` power-collapse with warm-boot GICv3/timer resume + always-on MMIO QTimer Frame 0 (`0x17c21000`, GIC SPI 8 / INTID 40) broadcast wakeup (`96.0%` idle time in C4; `81.5%` wall-clock C4 during display sleep) |
| Userland | iPhone X iOS 16.7.16 (20H392): `launchd`, `backboardd`, `SpringBoard`, lock/home screens, and stock apps on writable UFS/HFS+ root (`userdata`) |
| Display & Panel PM | R66456 (`PV`) 1080×2340 OLED panel (1125×2436 canvas cropped in hardware); `SweetMDSS` owns scanout pool and full `VIG0→LM0→PP0→INTF1` cold rebuild + Layer-1 real screen-off (`MDSS Core GDSC 0x3000` collapse `PWR_ON=0`, `disp_cc_pll1` STANDBY, display ARC lower, `C8-05/06` Apps RSC SLEEP/WAKE TCS). **Next active track (`D1–D4`)**: hardware A/B page-flip + `PP0_TX_DONE` + 60 Hz → zero-copy `IOSurface` direct scanout → per-frame command-mode kickoff |
| Clocks, RPMh, PDC, SMMU | Single-writer `IOQcomClockProvider`, `IOQcomGCC`, `IOQcomDispCC`, `IOQcomRPMhCC`, dual `IOQcomRSCChannel` executors (`DRV2`/`INTID 37` + `DRV0`/`INTID 161`), VRM/ARC/BCM; **`IOQcomPDC`** (126-pin table + 72-GPIO/USB3 LFPS wakeup claims for SPMI/TLMM/DWC3); multi-instance **`IOQcomSMMU`** (`apps-smmu 0x15000000` 4K Stage-1 + clock-gate-safe `gpu-smmu 0x02ca0000`); standard **`IOQcomRTC`** (PM8150 hardware RTC) |
| Touch, QUPv3 & GPI DMA | Three-layer ADT `IOService` stack (`IOQcomQUPv3 → IOQcomGeniI2C → SweetSynapticsTCM`) over 400 kHz hardware GPI DMA (`IOQcomGPIDMA`, dual SID `0x07b6`/`0x07a3`), zero CPU bit-bang, Synaptics deep-sleep + GPI/SMMU/clock parking on screen-off, hardware keys via `SweetSpmiInterruptMux` |
| USB, UFS & Battery | **`IOQcomDWC3`** with dual-PHY `SUSPHY` auto-suspend, VBUS↔QSCRATCH sync, full hot-replug re-enumeration (`DEPCMD_ENDTRANSFER` + PHY guard), and USB enumeration current reporting; **`IOQcomUFSHCI`** UFSHCI 3.0 hardware Auto-Hibernate8 (`AHIT=150 ms`); PM8150B SMB5 charging (`runtime3` + active 100/500 mA USB51 ICL + automatic wall-charger `HW_AUTO` fast charge + IRQ coalescing) |
| Logs & shutdown | USB CDC-ACM live console, persistent UFS log ring, differential scrolling early `fbcon`, PSCI shutdown/restart |

## Remaining work

- **Active roadmap — Display Performance & Power (`D1–D4`)** (see [Display Plan](docs/FRAMEBUFFER-PANEL-PLAN.md)):
  - **D1 (`0235`, real-silicon closed)**: Hardware A/B double-buffer page-flip + `PP0_TX_DONE` IRQ completion + native 60 Hz + bounded `SwapWait` (`1,295/1,295` flips, `0%` coalesced, `8 us` pending-first, 3/3 L1-3 cold wakes incl. Buffer B).
  - **D2 / D2b (`0236` verified / `0237` 2-slot pool)**: Zero-copy direct `IOSurface` scanout (`519` presents/15 s ~35 fps, `485 us` `CleanPoC_DcacheRegion`, L1-3 wake onto ZC surface `0xfdeb8000`; `0237` adds early-boot 2-slot `<4 GiB` pool for 100% zero-copy on both `id=2/3`).
  - **D3 (`0237`, in progress)**: Per-frame command-mode kickoff (disable `INTF1 autorefresh`, `CTL_START` only on new frame, 0 static DRAM/DSI traffic, bounded timeout fallback to `autorefresh`).
  - **D4**: Cleanup, default switches, and panic-screen kickoff/buffer adaptation.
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
