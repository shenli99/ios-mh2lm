# ios-mh2lm

在 LG G8X ThinQ（`mh2lm`，高通 SM8150 / 骁龙 855）上运行 iPhone X / D22AP 的 iOS 16.7.16 用户态。本项目继承 [ios-guacamole](https://github.com/wochgn/ios-guacamole) 与 [ios-sweet](https://github.com/dipa-studio/ios-sweet) 的 XNU 移植工作；它们的机型参数和启动命令不能直接用于 G8X。

截至 **2026-12-16**，最新实机闭环基线为 **`0343`（`full-source`，`mode7 / PV`，`qupv3` ADT，单 `4.75 GiB` RAM 镜像）**。全部基础平台与核心子系统主线均已 **100% 实机闭环**：**时钟/RPMh（`C0–C9`）**、**平台电源与核心总线（`L2/P/S/Q/G` + `PSCI-2b`）**、**显示零拷贝与按帧 Kickoff（`D1–D4`）**、**统一 UFS 3.0 与异核 IPC/PIL（`U0–U4`、`H0–H5`、`P0–P4` 含 ADSP 与 MPSS）**、**原生 WCN3990 Wi-Fi（`W0–W8`，含 802.11ac 866 Mbps、WPA3-SAE/PMF、128 MiB 压测）**、**原生 Adreno 640 GPU + `HakiosMetal.bundle`（`G0–G6` 及 Safari/CA 体验打磨）**、**SM8150 OSM CPU/L3 DVFS + 原生 iOS `sched_amp` 大小核调度（4E+4P）**、**全仓驱动 C++ ADT 化收口（`0331–0337`）**、**USB 热插拔闭环（`BUG-001` 关闭）**、**墙充 `+1.99 A` 快充**、**原生自动息屏（Auto-Lock）**以及**亮屏零残影纯黑淡入（`BUG-007` 关闭）**。拔线息屏待机底电流已达 **`-85 ~ -91 mA`（~0.33 W，C4 驻留 `92.7%–97.5%`）**。

[English](README.md) · [当前状态](docs/STATUS.md) · [文档索引](docs/README.md) · [基带与 SIM 卡计划](docs/BASEBAND-SIM-PLAN.md) · [有效交接](NOTES.md) · [构建指南](docs/BUILD-GUIDE.md)

## 已有能力与边界

| 模块 | 当前状态 |
|---|---|
| 启动、CPU、DVFS 与 PSCI | LG ABL → Mu-Silicium UEFI → UniXNU / DarwinBoot → 16 KiB 页 XNU（8 核、**`4.75 GiB` / `0x130000000`** 内存）。原生 iOS **`sched_amp`** Big.LITTLE（`4E` 小核 + `4P` 大/超大核）、GIC SPI 小核打散、零轮询 `sched_perfcontrol` **`IOQcomCpuOsm`** CPU/L3 调频，及完整 **`PSCI-2b`**：全 8/8 核（含 `cpu 0`）真掉电 `C4 rail-pc (0x40000004)` 与簇级 `D1+C4 (0x41000014)` + 常开 QTimer Frame 0（`0x17c21000` / INTID 40）广播唤醒（息屏 C4 驻留 `92.7%–97.5%`） |
| GPU 与原生 Metal | **100% 原生 Adreno 640（`0x06040001`）+ GMU + `HakiosMetal.bundle`**（`G0–G6` 闭环，零 LinuxKPI / 零 Vulkan）：`IOQcomGpuCC`、SM8150 V2 PDC/RSCC + GMU HFI v2、ZAP（`PAS 13` @ `0x99915000`）、SQE/PM4/SPI 300 硬中断 Fence 与 Hang 自愈、`IOQcomAdrenoUserClient`（`4096` 缓冲配额）、息屏 GMU Slumber、OPP 动态调频（`257–585 MHz` + DDR 带宽）；裁剪 Mesa 25.0.7 `ir3` 编译器（探针 `282/282` 全绿）+ 256 分桶磁盘缓存 + `64 MiB`/256 槽 BO 池，原生 60 Hz 驱动 `backboardd` / `SpringBoard` / `MobileSafari`（`WebKit.GPU`），配套 `hm_fprof` / `metal-prof.py` 单帧剖析 |
| 原生 Wi-Fi（WCN3990） | **全自包含原生 XNU C++ `W0–W8` 协议栈**：`IOQcomICNSS` + `IOQcomWcn3990`（5 单元解耦、CE64/HTC/256 槽 HTT64/WMI-TLV）+ `IOQcomWlanInterface`（`IO80211` `en0` + `wifid` + `configd` DHCP）。支持 2.4 GHz HT40（`300 Mbps`）与 5 GHz 802.11ac VHT80（`866 Mbps`）、Open / WPA2-PSK / **WPA3-SAE + 802.11w PMF**（`IOQcomSaeCrypto`）、`SweetKeyStore` 跨重启 Keychain 自动重连、息屏 `W6` STA 省电与 4 路崩溃自愈、关 Wi-Fi 真退 `WLAN_MODE=OFF`，实测 `128 MiB` 双向持续压测 **`82.3 / 64.5 Mbps`** 0 错 |
| 异核 IPC 与 PIL | 全单写者 ADT 异核底座（`H0–H5`）：`IOQcomSCM`（SMC64）、`IOQcomTcsrMutex`、`IOQcomSMEM`（v12）、`IOQcomAPCS`、`IOQcomQMP`（SPI 389）、`IOQcomSMP2P`、`IOQcomGLINK`、`IOQcomQRTR`、`IOQcomQMI`。**`IOQcomPIL`**（`P0–P4`）直接从只读 UFS LUN 4 `modem_a` 点亮 **ADSP（`PAS 1`）** 与 **MPSS（`PAS 4`，`0x8E000000 / 160 MiB`）**，配套 **`IOQcomModemServices`**（PD-Mapper + 只读快照 RMTFS + TFTP），实机发现 **46 个在线基带 QMI 服务**并验通 QMI `DMS` |
| 显示与面板电源 | R66456（`PV`）1080×2340 OLED（1125×2436 硬件裁剪、`sRGB` 色域）；`SweetMDSS` 完整冷重建 + MDSS Core GDSC 塌缩 + `C8-05/06` RSC SLEEP/WAKE TCS；**开机 12s 提前接管**（早于锁屏）+ 接管前息屏/亮屏安全暂缓 + 息屏清黑 Buffer A（彻底消除亮屏闪日志/旧画面，`BUG-007` 关闭）；**`D1–D4` 完结**：60 Hz 硬件 A/B 翻页（`PP0_TX_DONE`）、**100% 零拷贝 `IOSurface` 直扫**（`0 B` 拷贝）、vblank 对齐亮度 DCS、按帧 `CTL_START` Kickoff（`autorefresh=0`）、无锁 Panic 恢复 |
| 用户态与自动息屏 | iPhone X iOS 16.7.16（`20H392`）：`launchd`、`backboardd`、`SpringBoard`、`MobileSafari`、设置、控制中心运行于可写 UFS/HFS+ 根卷（`userdata`）；`SweetKeyStore` 持久化 Keychain；**`sweet-commcenter-stub`**（`com.apple.commcenter.xpc`）打通原生 **40s 变暗 → 60s 自动息屏**（`SpringBoard` 空闲唤醒 `33/s → 0/s`）；配套 `sweet-deployd` + `sweet-ctl.py` 局域网秒推/拉日志/免按键切 fastboot |
| 时钟、RPMh、PDC、SMMU、触控 | 单写者 `IOQcomClockProvider`/`GCC`/`DispCC`/`GpuCC`/`RPMhCC`、双 `IOQcomRSCChannel`、VRM/ARC/BCM、`IOQcomPDC`、多实例 `IOQcomSMMU`（`apps-smmu` + `gpu-smmu`）、`IOQcomRTC`、400 kHz GPI DMA 触控栈（`IOQcomQUPv3 → IOQcomGeniI2C → SweetSynapticsTCM`）含深睡停泊；早期板级/PMIC/USB/SPMI C 驱动已全部迁移为标准 C++ ADT `IOService`（`0331–0337`） |
| USB、UFS 与电池 | **`IOQcomDWC3` + `IOQcomDWC3Gadget`** 双 PHY `SUSPHY` + PHY 唤醒 DCTL 软复位（连续 3/3 拔插 0 错，`BUG-001` 关闭）；统一 **`IOQcomUFS`**（`U0–U4`：双通道 HS-G3B 11.6 Gbps、SPI 265 真中断、WCOMB、`QD=32`、98.5% 零拷贝 SG-PRDT、LUN 0/4/5 多分区 GPT 与硬件 `UTRLDBR` 写保护、`AHIT=150 ms`）；PM8150B SMB5 充电（电脑 USB 挂起态稳住 `500 mA` + 墙充自动释放 `HW_AUTO` 实测 **`+1,991 mA`** 快充） |

## 后续工作与边界

- **已完成主线计划（100% 实机闭环）**：
  - [时钟与 RPMh（`C0–C9`）](docs/CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md) · [平台低功耗与核心子系统（`L2/P/S/Q/G` + `PSCI-2b`）](docs/PLATFORM-POWER-AND-SUBSYSTEM-PLAN.md) · [显示重构与零拷贝（`D1–D4`）](docs/FRAMEBUFFER-PANEL-PLAN.md) · [统一 UFS 与异核 IPC/PIL（`U0–U4`、`H0–H5`、`P0–P4`）](docs/HETERO-IPC-AND-UFS-PLAN.md) · [原生 WCN3990 Wi-Fi（`W0–W8`）](docs/WIFI-WCN3990-PLAN.md) · [原生 Adreno 640 GPU 与 Metal（`G0–G6`）](docs/GPU-ADRENO640-NATIVE-PLAN.md)。
- **当前活跃下一主线 — 原生基带与 SIM 卡总计划（`B0`–`B6`）**（详见 [基带与 SIM 卡总计划](docs/BASEBAND-SIM-PLAN.md)）：
  - 淘汰临时 `sweet-commcenter-stub`，升级为**完整原生 iOS 16 `CommCenter`** 经自研 **`IOQcomBaseband`**（`AppleBaseband` + `AppleBasebandPCI` + `QMUX ↔ QRTR` 桥接）与 **SM8150 IPA v4.1 / GSI v2.0（`pdp_ip0`）** 直驱实机在线的 SM8150 MPSS（`PAS 4`，46 个 QMI 服务）：
    - **`B0–B2`**：内核 QMI `DMS`/`UIM`/`NAS` 只读实测基线（摸清 SIM 槽位、ICCID、IMEI、射频上线）→ 实现 **`IOQcomBaseband`**（`AppleBaseband` + `AppleBasebandPCIInterface` + `QMUX ↔ QRTR` CTL 与服务路由）→ 启动原版 iOS 16 `CommCenter` 实现真实 SIM 识别、运营商名称、信号格、关于本机 IMEI/ICCID、飞行模式与原生自动息屏（下线临时 stub）。
    - **`B3–B5`**：实现 **SM8150 IPA v4.1 + GSI v2.0**（`0x01E00000` / `0x01E04000`、`ipa_fws` `PAS 15` @ LG G8X `0x99900000/64 KiB`、`apps-smmu` SID `0x520`/`0x522`、QMI IPA `0x31` + DPM `0x37` + WDA `0x18`）→ 打通 **BSD `pdp_ip0..3` QMAP 蜂窝数据面**（4G LTE 联网、Wi-Fi/蜂窝切换）→ **SMS（`WMS`）与低功耗/EFS/SSR 加固**。
    - **`B6`**：待 ADSP 音频子系统就绪后衔接语音通话（`QMI VOICE`）与音频路由。
- **尚未覆盖**：蓝牙（WCN3990 BT）、音频（ADSP Slimbus/WCD9341/TFA9872）、相机及蜂窝语音音频通路。Setup/激活和安全策略仍是移植环境配置，AppleKeyStore/AMFI 存根不提供原机数据保护。已知问题见 [BUGS](docs/BUGS.md)。

## 构建与测试

支持本地 Linux **4–15 秒增量构建**（[LOCAL-LINUX-BUILD.md](docs/LOCAL-LINUX-BUILD.md)，`bash tools/build-local-linux.sh`）以及 **CircleCI** 云编译（[circleci.yml](.github/workflows/circleci.yml)，`machine_config=MH2LM` / `kernel_config=DEVELOPMENT`）。本地包含 ARM64 Mach-O 交叉编译、`tools/tests/` 下 ASan/UBSan 与变异测试套件及 `require_marker` 门禁。所有实机测试仅使用 `fastboot boot`（禁止 `fastboot flash`）。详见 [构建指南](docs/BUILD-GUIDE.md)。

## 目录结构

| 路径 | 用途 |
|---|---|
| `dxb/xnu/`、[XNU说明](xnu/README.md) | `full-source` 分支完整 XNU 内核源码（MH2LM 驱动位于 `iokit/Kernel/arm/` 与 `bsd/dev/`） |
| `gpu/hakios-metal/` | 原生 Adreno 640（`0x06040001`）Metal 插件（`HakiosMetal.bundle`，AIR→NIR→ir3，直出 PM4） |
| `tools/`、`tools/tests/` | ADT 生成、本地 Linux 构建、`sweet-deployd`/`sweet-ctl.py`、`sweet-commcenter-stub`、`metal-prof.py`、日志解码及 ASan/UBSan + 变异验证套件 |
| `docs/`、`docs/clock-plan/`、`NOTES.md` | 活跃与完结计划文档、`STATUS.md`、`BUGS.md` 与交接记录 |
| `shim/`、[GUACAMOLE](GUACAMOLE.md) | 继承的启动与一加硬件参考，非当前 MH2LM 操作入口 |

设备 dump、备份、序列号、Apple 固件/根卷及生成的 kernel/buildtree 不入 git。本仓库不分发 iOS。感谢 Apple 开源项目、BearSSL、Mesa（`ir3`/NIR）、blacktop/darwin-xnu-build、UniXNU、Mu-Silicium、ios-guacamole、ios-sweet、hackios-raphael、hakios-metal 及 LG/Qualcomm 开源硬件参考。
