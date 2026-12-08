# ios-mh2lm

Apple iOS 16.7.16 userland on the **LG G8X ThinQ** (`mh2lm`, Qualcomm SM8150 / Snapdragon 855), using an XNU-8796 kernel and the iPhone X / D22AP identity. This port builds on [ios-guacamole](https://github.com/wochgn/ios-guacamole) and [ios-sweet](https://github.com/dipa-studio/ios-sweet); their board parameters and boot commands are not MH2LM instructions.

As of **2026-12-08**, the phone reaches SpringBoard, opens apps, accepts touch and hardware keys, controls brightness, charges the battery, and completes full **display-core power-down & cold rebuild** across consecutive screen-off/wake cycles. The latest hardware-verified baseline is **`0203` (`full-source`, `mode7 / PV`, `ADT_DISPCC`)**, closing the clock & display power-management milestones **`C0`–`C6` + `C9` + Layer-1 real screen-off (`L1-1`–`L1-4`, including `C5-02`/`C5-03`/`C5-08`/`C8-07`/`C9-04`/`C9-05`)**. See the [C9-05 delivery boundary](docs/clock-plan/C9-05-DELIVERY.md).

[中文说明](README.zh-CN.md) · [Current status](docs/STATUS.md) · [Documentation](docs/README.md) · [Active handoff](NOTES.md) · [Build guide](docs/BUILD-GUIDE.md)

## What works

| Area | Current state |
|---|---|
| Boot, CPU, storage | LG ABL → Mu-Silicium UEFI → UniXNU / DarwinBoot → XNU; 16 KiB pages, 8 cores, 3 GiB configured memory window, UFS and a writable HFS+ root in `userdata` |
| Userland | iPhone X iOS 16.7.16 (20H392): launchd, backboardd, SpringBoard, lock/home screens and stock apps; root configuration includes port-specific adjustments |
| Display | 1125×2436 canvas cropped to the 1080×2340 panel; `SweetMDSS` owns scanout buffer A and rebuilds the `VIG0→LM0→PP0→INTF1` pipeline (including cold hardware POR restore of `DISP_INTF_SEL` and Display RSC v2 init after core GDSC power loss). Hardware RD_PTR runs at ~60 Hz; CPU copying remains ~30 Hz |
| Panel, backlight & screen-off PM | R66456 (`PV`) panel, full ON/OFF tables, SDR colour, HS brightness, and Layer-1 real screen-off power-down (`0198`–`0203`): screen-off shuts down panel/DSI PHY, zeros `CN0` & `[MM1,MM0]`/`MC0`/`SH0`/`ACV`, gates all 10/10 DISPCC branches, parks `MDP`/`AHB` RCGs on XO, stops `disp_cc_pll1` into STANDBY (`C5-08`), collapses `MDSS Core GDSC (0x3000)` to `PWR_ON=0` (`C5-03`), and lowers display ARC off Turbo; wake reverses ARC → cold powers on `MDSS Core GDSC` (`C5-02`) → restores clocks & pipeline (`C8-07`) across consecutive cycles |
| Clocks & RPMh | Single-writer `IOQcomClockProvider`, `IOQcomGCC` (C2), `IOQcomDispCC` (C5/C6), `IOQcomRPMhCC` (C4), dual independent `IOQcomRSCChannel` executors (apps `DRV2`/`INTID 37` + display `DRV0`/`INTID 161`), `IOQcomRPMhVRM` (`ldoc3`), `IOQcomRPMhARC` (`cx`/`mx`/`mmcx`), `IOQcomRPMhBCM` (`CN0`), and `IOQcomDispBCM` (`[MM1,MM0]`); retired legacy direct display RSC & `[MM1,MM0]` paths removed (`C9-04`, zero direct writes in `SweetMDSSCore`/`Clock`/`NoC`) |
| Input and USB | IRQ-driven Synaptics TouchComm touch, three hardware keys and DWC3 CDC-ACM logging. Touch still uses GPIO bit-bang I²C; USB is a board-specific gadget |
| Battery | `runtime3` completed CC→CV→hardware termination to 100%; `0196` resolved 500 mA USB transient AICL/UV oscillation (`SB_USB` low-3-bit guard). The 0169 temperature route attaches cleanly; natural temperature IRQ and cold C-to-C PD role check remain open |
| Logs and shutdown | USB live console, persistent UFS log ring, PSCI shutdown/restart |

## Remaining work

Rendering is still on the CPU (a 60 Hz hardware scan does not establish a 60 fps UI), and initial boot pixels/console plus protected inherited clocks (`GCC_DISP_*`, UFS/USB clocks, shared `ldoc3`/`ldoa5`, `disp_cc_pll0`) still rely on ABL. Whole-device suspend is not yet implemented: `SweetCPU` does not yet support PSCI `CPU_SUSPEND`, legacy peripheral drivers (`sweet_usb`, `sweet_ufs`, etc.) do not yet participate in IOKit Power Plane suspend, and several missing-hardware iOS daemons continue to respawn while the screen is off. See [C9-05 delivery](docs/clock-plan/C9-05-DELIVERY.md) and the [display plan](docs/FRAMEBUFFER-PANEL-PLAN.md).

There are no validated GPU, Wi-Fi, Bluetooth, cellular, audio or camera drivers in this port. Setup/activation and security policies use bring-up configuration; permissive AMFI and compatibility stubs such as AppleKeyStore do not provide the original device's data protection. This is an experimental port with incomplete phone functionality. Known issues are tracked in [BUGS](docs/BUGS.md).

## Build and test

The active kernel CI is **CircleCI**, configured in [.github/workflows/circleci.yml](.github/workflows/circleci.yml), with `machine_config=MH2LM` and `kernel_config=DEVELOPMENT`. The user pushes and downloads the kernel/buildtree artifacts; the agent verifies patched sources, markers and hashes, packages ABI608 images, and reads them back. Follow the [build guide](docs/BUILD-GUIDE.md) for exact commands and responsibilities.

The Android boot image contains BootShim + Mu FD + LG DTB in its kernel segment, and XNU/ADT/menu files in a 32 MiB FAT16 ramdisk. MH2LM uses this UEFI path. The inherited guacamole bare-metal shim and the early 512 KiB FV payload are historical references. The iPhone X `/product` ADT properties remain required for userland artwork; Apple device trees are local inputs, not repository assets.

Temporary tests use `fastboot boot` against the existing UFS/HFS+ root. The historical persist4 image and the latest a39 test image are separate artifacts; test acceptance does not imply installation into `boot_a`/`boot_b`. Partition writes and persistent boot changes follow the explicit procedure in the build guide.

## Roadmap and repository

Next: **`C8` suspend foundation** (`C8-01` software SLEEP demand → `C8-02` WAKE demand → `C8-04` IOKit Power Plane integration), followed by **Layer-2 screen-off power reduction** (peripheral suspend for USB/UFS/touch and stopping background daemon respawn storms) and **CPU idle / PSCI `CPU_SUSPEND`**. Further display work includes F5 direct scanout and optional remaining peripheral migrations.

| Path | Purpose |
|---|---|
| `dxb/xnu/`, [XNU notes](xnu/README.md) | Full XNU kernel source on `full-source` (MH2LM drivers under `iokit/Kernel/arm/` and `bsd/dev/`) |
| `tools/` | ADT generation, artifact/image checks, logging and local ASan/UBSan test suites |
| `docs/`, `docs/clock-plan/`, `NOTES.md` | Plans, clock-system delivery (`C9-05`), version evidence and active handoff |
| `shim/`, [GUACAMOLE.md](GUACAMOLE.md) | Inherited implementation and OnePlus hardware reference |

Device dumps, backups, serial numbers, Apple firmware/root images and generated kernels/buildtrees are excluded from git. iOS itself is not distributed here. Thanks to Apple's open-source projects, BearSSL, blacktop/darwin-xnu-build, UniXNU, Mu-Silicium, ios-guacamole, ios-sweet, and LG/Qualcomm's published hardware sources.
