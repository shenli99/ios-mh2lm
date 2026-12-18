# MH2LM 文档入口

更新：2026-12-18。目标设备是 LG G8X（`mh2lm` / SM8150）；`sweet` 与 `guacamole` 仅为继承来源，不能直接套用其机型参数或刷写命令。

## 核心入口与计划状态总览

| 文档 | 状态 | 说明 |
|---|---|---|
| [当前状态](STATUS.md) · [有效交接](../NOTES.md) | **活跃（最新 `0408`）** | 当前实机闭环基线（`B0–B7` 原生基带/4G/VoLTE/IOKit 标准化 + `G0–G6` 原生 GPU/Metal + `W0–W8` 原生 Wi-Fi + `CPUOSM`/`sched_amp` + C++ ADT 迁移 + `sweet-power-check.py` + `D1–D4`/`U0–U4`/`H0–H5`/`P0–P4`/`PSCI-2b` 全完结） |
| [原生音频子系统与震动驱动总计划（`V0–V2` + `A0–A6`）](AUDIO-HAPTICS-PLAN.md) | **🚀 活跃规划（下一主线 `V0–V2` + `A0–A6`）** | 共享 `qupv3_0 / se4_i2c` 总线、Dongwoon `DW7800`（`0x59`）PCM-FIFO 线性马达震动（`"vibrator"` + D22AP 闭环 `"Actuator"`）、ADSP APR（`"apr_audio_svc"`）、双 Cirrus Logic `CS35L41`（`0x40`/`0x41`，`SEC_MI2S_RX`）双扬声器与听筒、iOS 16 `mediaserverd`/`VirtualAudio.plugin`、`WCD934x`（Tavil）SLIMbus 模拟麦、VoLTE 语音媒体通路及可选 `ES9218P`（`0x48`）3.5 mm / Hi-Fi DAC |
| [原生基带与 SIM 卡（MPSS / AppleBasebandPCI / QMUX-QRTR / IPA v4.1 / VoLTE）总计划](BASEBAND-SIM-PLAN.md) | **✅ 已完结（`0390–0408` `B0–B7` 100% 闭环）** | 正式退役 `sweet-commcenter-stub`；原版 iOS 16.7.16 `CommCenter` 直驱 SM8150 MPSS + `IOQcomIPA` / `pdp_ip0..3` 实现中国电信 `460-11` 4G LTE（`57.79 Mbps`）、3GPP IPsec-AKA VoLTE `SIP/2.0 200 OK` `active (sms,voice)`、双向通话信令与双向短信、3 格实心信号、`B7` IOKit 标准化与 `sweet-power-check.py` |
| [原生 GPU（Adreno 640 + Native Metal）总计划](GPU-ADRENO640-NATIVE-PLAN.md) | **✅ 已完结（`0319`–`0339` 闭环）** | SM8150 V2 Adreno 640 (`0x06040001`) 原生 XNU 驱动（`IOQcomGpuCC` + GMU/HFI + `gpu-smmu` + ZAP `PAS 13` + PM4/SPI 300 + `IOUserClient` + GMU Slumber + OPP DVFS）与 `HakiosMetal.bundle` 原生 Metal 60 Hz 桌面/Safari 硬件渲染（`G0–G6` 全绿 + `0338–0339` BO 池/ENOMEM/GMEM 打磨） |
| [原生 Wi-Fi（WCN3990）总计划](WIFI-WCN3990-PLAN.md) | **✅ 已完结（`0321` `W0–W8` 100% 闭环）** | `W0–W8` 全主线实机闭环：2.4G HT40 (`300 Mbps`) + 5G VHT80 (`866 Mbps`)、WPA2-PSK + **WPA3-SAE/PMF**、`SweetKeyStore` 持久化、息屏 `W6` 省电/崩溃自愈、关 Wi-Fi 真退 `WLAN_MODE=OFF` 及 `128 MiB` 双向 `82.3/64.5 Mbps` 压测 |
| [异核通信栈与 UFS 优化总计划](HETERO-IPC-AND-UFS-PLAN.md) | **✅ 已完结（`0256` 100% 闭环）** | 统一 `IOQcomUFS` 驱动重构/双通道 11.6 Gbps/多 LUN 写保护（`U0–U4`）、`IOQcomSCM` + 异核 IPC 栈 `SMEM→QMP→SMP2P→GLINK→QRTR→QMI`（`H0–H5`）与 `IOQcomPIL` / ADSP / MPSS 点亮（`P0–P4`） |
| [显示重构与零拷贝计划](FRAMEBUFFER-PANEL-PLAN.md) | **✅ 已完结（`0238` / `0343` 闭环）** | `F0–F3`/`PD0–PD5` 及 **`D1–D4`** 全部完结；`0341–0343` 补齐 12s 提前接管、接管前息屏/亮屏安全暂缓与息屏 Buffer A 清黑 |
| [平台低功耗与核心子系统计划](PLATFORM-POWER-AND-SUBSYSTEM-PLAN.md) | **✅ 已完结（`0234` / `0329` 闭环）** | Track L2 / P / S / Q / G + Layer-3 `PSCI-2b` 全部完结；`0328–0329` 新增 `IOQcomCpuOsm` 零轮询 DVFS 与原生 iOS `sched_amp` 4E+4P 大小核调度 |
| [时钟与 RPMh 总计划](CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md) · [C9-05 交付](clock-plan/C9-05-DELIVERY.md) | **✅ 已完结（`0203` 闭环）** | `C0`–`C6`/`C8`/`C9` 与第一层真实息屏（MDSS Core GDSC 真塌缩/冷重建）全部实机收口 |
| [GPIO IRQ 分批计划](GPIO-IRQ-IMPLEMENTATION-PLAN.md) | **✅ 已完结（归档）** | `TLMMGPIOController` 汇总中断与 `AGPIO` 延迟绑定均已实机闭环 |
| [电池实现计划](BATTERY-IMPLEMENTATION-PLAN.md) · [runtime3 充电](BATTERY-BASIC-CHARGE.md) | **✅ 已完结（`0227` / `0341` 闭环）** | `runtime3` 充电、USB51 限流、墙充 `FLOAT/DCP` 自动 `HW_AUTO` 快充（`+1,991 mA`）、USB suspend 保 `500 mA` 与 IRQ 风暴合并均已实机闭环 |
| [完整面板驱动 PD0–PD5](PANEL-FULL-DRIVER-PLAN.md) | **✅ 主体已完结（归档）** | `mode7` 管线重建、供电/DSI/PHY/PLL 生命周期与核心断电冷恢复均已实机闭环 |
| [早期 Adreno 640 调研（guacamole）](GPU-ADRENO640.md) · [IRQ/显示早期路线](IRQ-FRAMEBUFFER-PLAN.md) | **📦 历史归档** | 早期调研与总览，已被上述完结计划替代 |
| [本地 Linux 编译](LOCAL-LINUX-BUILD.md) · [构建指南](BUILD-GUIDE.md) · [云编译记录](CLOUD-BUILD-CIRCLECI.md) | **活跃** | 本地 Debian 13 4–15s 增量构建、CircleCI 构建、单 `4.75g` 打包、`fastboot boot` 与日志提取 |
| [驱动架构](CURRENT-DRIVER-ARCHITECTURE.md) · [TLMM 清单](TLMM-CAPABILITIES-AND-GAPS.md) | **参考** | 驱动职责、硬件寄存器与接口边界 |
| [已知问题](BUGS.md) | **活跃** | 尚存问题与边界跟踪（`BUG-001` 与 `BUG-007` 已关闭） |

## 按模块查阅（含历史验收证据）

- **音频与震动**：活跃规划见 [AUDIO-HAPTICS-PLAN.md](AUDIO-HAPTICS-PLAN.md)（`V0–V2` `DW7800` 震动 + `A0–A6` ADSP APR / 双 `CS35L41` / `WCD934x` / VoLTE 语音媒体通路）。
- **基带与 SIM 卡**：完结记录见 [BASEBAND-SIM-PLAN.md](BASEBAND-SIM-PLAN.md)（`B0–B7`）；底层 MPSS `PAS 4` + RMTFS/PD-Mapper/TFTP + 46 QMI 服务基线见 [HETERO-IPC-AND-UFS-PLAN.md](HETERO-IPC-AND-UFS-PLAN.md)。
- **GPU 与 Metal**：完结记录见 [GPU-ADRENO640-NATIVE-PLAN.md](GPU-ADRENO640-NATIVE-PLAN.md)（`G0–G6`）。
- **无线与密钥持久化**：完结记录见 [WIFI-WCN3990-PLAN.md](WIFI-WCN3990-PLAN.md)（`W0–W8`）。
- **显示与面板**：完结记录见 [FRAMEBUFFER-PANEL-PLAN.md](FRAMEBUFFER-PANEL-PLAN.md)（`D1–D4`）；历史 Lineage 对照见 [全流程审计](PANEL-LINEAGE-FULL-FLOW-AUDIT.md)。
- **平台总线与功耗**：[平台演进计划（已完结）](PLATFORM-POWER-AND-SUBSYSTEM-PLAN.md)、[时钟总计划（已完结）](CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md)、[RPMh 完成 IRQ](PANEL-RPMH-COMPLETION-IRQ.md)、[SPMI 事务](SPMI-TRANSACTIONS.md)。
- **输入 / IRQ**：[按键](KEY-IRQ-HARDWARE-BASELINE.md)、[触摸](TOUCH-IRQ-HARDWARE-BASELINE.md)、[USB](USB-IRQ-HARDWARE-BASELINE.md)、[共享 Mux](MUX-IOSERVICE.md) 与 [Consumer](MUX-CONSUMERS.md)。
- **构建与补丁**：[ABI608](BOOTARGS-ABI-0121A14.md)、[本地 Linux 编译](LOCAL-LINUX-BUILD.md)、[构建指南](BUILD-GUIDE.md)、[云编译记录](CLOUD-BUILD-CIRCLECI.md)、[XNU 说明](../xnu/README.md)。

## 维护约定

1. 每次实机闭环优先更新 [STATUS.md](STATUS.md) 与对应计划状态，记录提交 SHA、内核/镜像/日志哈希。
2. 已完结或被替代的计划在索引与页首明确标明 `已完结` 或 `历史归档`，避免误导后续推进。
3. 设备 dump、序列号、内核/固件/Apple 产物与原始日志不入 git。
