# ios-mh2lm

在 LG G8X ThinQ（`mh2lm`，高通 SM8150 / 骁龙 855）上运行 iPhone X / D22AP 的 iOS 16.7.16 用户态。本项目继承 [ios-guacamole](https://github.com/wochgn/ios-guacamole) 与 [ios-sweet](https://github.com/dipa-studio/ios-sweet) 的 XNU 移植工作；它们的机型参数和启动命令不能直接用于 G8X。

截至 **2026-12-09**，最新实机闭环基线为 **`0238`（`full-source`，`mode7 / PV`，`qupv3` ADT，`D1–D4` 100% 实机完结 + `4.75 GiB` RAM 实机验证）**。**时钟/RPMh 总计划（`C0`–`C9`）**、**平台低功耗与核心子系统演进计划（Track L2 / P / S / Q / G + 第三层 `PSCI-2b`）**以及**显示性能与亮屏功耗路线（`D1–D4`）**均已 **100% 实机完结**：全 8/8 核（含 `cpu 0`）真掉电 `C4 rail-pc (0x40000004)` 与簇级 `D1+C4 (0x41000014)` 配合常开 QTimer Frame 0 广播定时器稳定运行，触控已全面切换 400 kHz 硬件 QUPv3/GPI DMA I²C + 深睡停泊，USB 支持完整热插拔重枚举与主动限流，UFS 已开 UFSHCI 3.0 硬件 Auto-Hibernate8，显示具备完整核心 GDSC 塌缩冷重建、60 Hz 硬件翻页（`PP0_TX_DONE`）、**100% 零拷贝直扫**（`0 B` 拷贝、`512 us` `CleanPoC`）、**按帧 Kickoff**（`autorefresh=0`，静止零 DRAM/DSI 扫描流量）及无锁 Panic 屏幕恢复（`0x9d200000` + `autorefresh=0x80000001`）。实机同时验证将连续 5 GiB `bank2+bank3`（`0xC0000000–0x200000000`）中的可用内存由 `3.00 GiB` 扩至 **`4.75 GiB`（`0x130000000`，`311,296` × 16 KiB 页）** 零错误点亮。

[English](README.md) · [当前状态](docs/STATUS.md) · [文档索引](docs/README.md) · [有效交接](NOTES.md) · [构建指南](docs/BUILD-GUIDE.md)

## 已有能力与边界

| 模块 | 当前状态 |
|---|---|
| 启动、CPU 与 PSCI 功耗管理 | LG ABL → Mu-Silicium UEFI → UniXNU / DarwinBoot → 16 KiB 页 XNU（8 核；标准 3 GiB ADT 与实机验证的 **`4.75 GiB` / `0x130000000`** 窗口）。完整 **`PSCI-2b`**：全 8/8 核（含 `cpu 0`）真掉电 `C4 rail-pc (0x40000004)` 与簇级 `D1+C4 (0x41000014)` + 暖启动 GICv3/定时器恢复 + 常开 MMIO QTimer Frame 0（`0x17c21000` / GIC SPI 8 INTID 40）广播唤醒（真掉电占全部空闲 96.0%，息屏窗口墙钟 C4 占比 81.5%） |
| 用户态 | iPhone X iOS 16.7.16（20H392）：`launchd`、`backboardd`、`SpringBoard`、锁屏/桌面及系统应用，运行于 UFS 可写 HFS+ 根卷（`userdata`） |
| 显示与面板电源 | R66456（`PV`）1080×2340 OLED 面板（1125×2436 硬件裁剪）；`SweetMDSS` 完整 `VIG0→LM0→PP0→INTF1` 冷重建 + 第一层真实息屏（`MDSS Core GDSC 0x3000` 塌缩 `PWR_ON=0`、`disp_cc_pll1` STANDBY、显示 ARC 降档、`C8-05/06` Apps RSC SLEEP/WAKE TCS）；**`D1–D4` 100% 完结**：60 Hz 硬件 A/B 翻页（`PP0_TX_DONE` + `SwapWait`）、**100% 零拷贝 `IOSurface` 直扫**（早启动双槽 `<4 GiB` 池、`0 B` 拷贝、`512 us` `CleanPoC`）、**按帧 `CTL_START` Kickoff**（`autorefresh=0`，静止零 DRAM/DSI 流量）及无锁 Panic 屏幕恢复 |
| 时钟、RPMh、PDC、SMMU、RTC | 单写者 `IOQcomClockProvider`/`GCC`/`DispCC`/`RPMhCC`、双 `IOQcomRSCChannel` 执行器、VRM/ARC/BCM；**`IOQcomPDC`**（126 脚表 + 72-GPIO/USB3 LFPS 唤醒，SPMI/TLMM/DWC3 三方闭环）；多实例 **`IOQcomSMMU`**（`apps-smmu 0x15000000` 4K Stage-1 + 时钟门控安全 `gpu-smmu 0x02ca0000`）；标准硬件 **`IOQcomRTC`**（PM8150） |
| 触控、QUPv3 与 GPI DMA | 三层 ADT 标准 `IOService` 触控栈（`IOQcomQUPv3 → IOQcomGeniI2C → SweetSynapticsTCM`），400 kHz 硬件 GPI DMA（`IOQcomGPIDMA`，双 SID `0x07b6`/`0x07a3`），彻底下线 CPU bit-bang，息屏自动深睡并停泊 GPII/SMMU/时钟；三键经 `SweetSpmiInterruptMux` 中断驱动 |
| USB、UFS 与电池 | **`IOQcomDWC3`** 双 PHY `SUSPHY` 自动休眠、VBUS↔QSCRATCH 热拔插同步、完整热插拔重枚举（`DEPCMD_ENDTRANSFER` + PHY 守卫）与枚举电流联动；**`IOQcomUFSHCI`** UFSHCI 3.0 硬件 Auto-Hibernate8（`AHIT=150 ms`）；PM8150B SMB5 充电（`runtime3` + 主动 100/500 mA USB51 限流 + 壁充自动释放 `HW_AUTO` 快充 + IRQ 风暴合并） |
| 日志与关机 | USB CDC-ACM 实时日志、UFS 持久日志环、早期 `fbcon` 差异滚屏、PSCI 关机/重启 |

## 后续工作与边界

- **已完成显示性能与亮屏功耗路线（`D1–D4`，`0238` 100% 实机完结）**（详见 [显示重构计划](docs/FRAMEBUFFER-PANEL-PLAN.md)）：
  - **D1（`0235`）**：A/B 双缓冲硬件翻页 + `PP0_TX_DONE` 完成中断 + 原生 60 Hz + 真实 `SwapWait`（`1,295/1,295` 翻页、`coalesced=0`、`pending-first=8 us`、3/3 L1-3 含 Buffer B 冷唤醒）；
  - **D2 / D2b（`0236`/`0237`）**：早启动双槽 `<4 GiB` 连续池 + `IOSurface` 零拷贝直扫（`953/953` = `100%` 零拷贝、`0 B` CPU 拷贝、`512 us` `CleanPoC`、L1-3 冷唤醒直指 `id=2/3`）；
  - **D3（`0237`）**：Command-Mode 按帧 Kickoff（关闭 `INTF1 autorefresh`，`951/951` `CTL_START`、`fallbacks=0`、静止 2 分钟+ 零 DRAM/DSI 扫描流量且 `59.95 Hz` RD_PTR 稳定、L1-3 唤醒自动重入）；
  - **D4（`0238`）**：无锁 Panic 屏幕恢复钩子（亮屏 panic 自动切回 ABL `0x9d200000` + `autorefresh=0x80000001`，息屏 GDSC 掉电时零 MMIO 写）+ 默认 60 Hz 清理，并同步实机验证 **`4.75 GiB`（`0x130000000`，`311,296` × 16 KiB 页）** RAM 扩容零错误通过。
- **当前活跃新总计划 — 统一 `IOQcomUFS` 与异核通信栈 / PIL 点亮**（详见 [异核通信栈与 UFS 优化总计划](docs/HETERO-IPC-AND-UFS-PLAN.md)，已启动 **`U0`**）：
  - **Track U（`U0–U4`）**：合并 `IOQcomUFSHCI` 与 `sweet_ufs.c` 为统一 ADT `IOService` **`IOQcomUFS`**（按 `IOBlockStorageDevice` 语义设计接口），修 `CAP.AUTOH8` 与 `MNTK_SSD`、探测 UniPro 链路、建立多 LUN GPT（LUN 4 `modem_a`/`dsp_a`、LUN 5 `modemst1/2`/`fsg`/`fsc`）与默认只读/`boot-arg` 白名单写保护（`ufsrwparts=`），接入 GIC SPI 265 真中断 + WCOMB 描述符并升级 `QD=32` + 直连 SG-PRDT。
  - **Track H（`H0–H5`）**：标准模块化 ADT `IOService` 异核底座——`IOQcomSCM`（SMC64）→ `IOQcomTcsrMutex` + `IOQcomSMEM` → `IOQcomAPCS` + `IOQcomQMP`（`SPI 389`）→ 真中断 `IOQcomSMP2P`（强制 `DSP_STOP → STOP_ACK` 关机栅栏）→ 真中断 `IOQcomGLINK` → `IOQcomQRTR` + `IOQcomQMI`。
  - **Track P（`P0–P4`）**：`IOQcomPIL`（严格按 LG G8X `+18 MiB` 保留内存表，直接从 UFS LUN 4 只读加载签名固件）→ 首批点亮 **ADSP（PAS 1）** → **RMTFS / TFTP / PD-Mapper** → **MPSS（PAS 4）** 与 QMI `DMS` 实机闭环。
- **尚未覆盖**：GPU（Adreno 640 / GMU）渲染、Wi-Fi、蓝牙、蜂窝、音频、相机等驱动尚未实现。Setup/激活和安全策略仍是移植环境配置，AppleKeyStore/AMFI 等兼容存根不提供原机数据保护。已知问题见 [BUGS](docs/BUGS.md)。

## 构建与测试

内核在 **CircleCI** 构建（[circleci.yml](.github/workflows/circleci.yml)，`machine_config=MH2LM` / `kernel_config=DEVELOPMENT`）。本地包含 ARM64 Mach-O 交叉编译、`tools/tests/` 下 ASan/UBSan 与变异测试套件及 `require_marker` 门禁。所有实机测试仅使用 `fastboot boot`（禁止 `fastboot flash`）。详见 [构建指南](docs/BUILD-GUIDE.md)。

## 目录结构

| 路径 | 用途 |
|---|---|
| `dxb/xnu/`、[XNU说明](xnu/README.md) | `full-source` 分支完整 XNU 内核源码（MH2LM 驱动位于 `iokit/Kernel/arm/` 与 `bsd/dev/`） |
| `tools/`、`tools/tests/` | ADT 生成、产物核对、镜像打包、日志解码及本地 ASan/UBSan + 变异验证套件 |
| `docs/`、`docs/clock-plan/`、`NOTES.md` | 活跃与归档计划文档、`STATUS.md` 与交接记录 |
| `shim/`、[GUACAMOLE](GUACAMOLE.md) | 继承的启动与一加硬件参考，非当前 MH2LM 操作入口 |

设备 dump、备份、序列号、Apple 固件/根卷及生成的 kernel/buildtree 不入 git。本仓库不分发 iOS。感谢 Apple 开源项目、BearSSL、blacktop/darwin-xnu-build、UniXNU、Mu-Silicium、ios-guacamole、ios-sweet 及 LG/Qualcomm 开源硬件参考。
