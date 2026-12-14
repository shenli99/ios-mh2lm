# MH2LM 文档入口

更新：2026-12-14。目标设备是 LG G8X（`mh2lm` / SM8150）；`sweet` 与 `guacamole` 仅为继承来源，不能直接套用其机型参数或刷写命令。

## 核心入口与计划状态总览

| 文档 | 状态 | 说明 |
|---|---|---|
| [当前状态](STATUS.md) · [有效交接](../NOTES.md) | **活跃（最新 `0299`）** | 当前实机闭环基线（`W0–W7b` 原生 Wi-Fi + `SweetKeyStore` 持久化 + `D1–D4` + `U0–U4` + `H0–H5` + `P0–P4` + `PSCI-2b` 全完结） |
| [原生 GPU（Adreno 640 + Native Metal）总计划](GPU-ADRENO640-NATIVE-PLAN.md) | **🚀 活跃推进（当前 `G0`）** | LG G8X SM8150 V2 Adreno 640 (`0x06040001`) 原生 XNU 驱动（`IOQcomGpuCC` + GMU/HFI + `gpu-smmu` + ZAP `PAS 13` + PM4/SPI 300 + `IOUserClient` + `SweetSurface` 同步）与 `hakios-metal` 原生 Metal 硬件渲染（`G0–G6`） |
| [原生 Wi-Fi（WCN3990）总计划](WIFI-WCN3990-PLAN.md) | **✅ 主体已完结（`0299` `W0–W7b` 闭环）** | `W0–W7b`（`IOQcomICNSS` + `IOQcomWcn3990` + iOS 16 `en0`/`wifid` + `SweetKeyStore` + 息屏 PS/崩溃自愈 + VHT/HT40 300 Mbps + 关 Wi-Fi 真退 `WLAN_MODE=OFF`）实机全通；`W7c`（WPA3-SAE + 802.11w PMF）宿主机全杀待 WPA3 路由补测；`W8` 大流量压测待 GPU/下载就绪后补测 |
| [异核通信栈与 UFS 优化总计划](HETERO-IPC-AND-UFS-PLAN.md) | **✅ 已完结（`0256` 100% 闭环）** | 统一 `IOQcomUFS` 驱动重构/双通道 11.6 Gbps/多 LUN 写保护（`U0–U4`）、`IOQcomSCM` + 异核 IPC 栈 `SMEM→QMP→SMP2P→GLINK→QRTR→QMI`（`H0–H5`）与 `IOQcomPIL` / ADSP / MPSS 点亮（`P0–P4`） |
| [显示重构与零拷贝计划](FRAMEBUFFER-PANEL-PLAN.md) | **✅ 已完结（`0238` 100% 闭环）** | `F0–F3`/`PD0–PD5` 及 **D1（A/B 硬件翻页/60 Hz/`PP0_TX_DONE`）→ D2/D2b（100% 零拷贝直扫）→ D3（按帧 Kickoff）→ D4（Panic 恢复与收口）** 全部实机完结 |
| [平台低功耗与核心子系统计划](PLATFORM-POWER-AND-SUBSYSTEM-PLAN.md) | **✅ 已完结（`0234` 100% 闭环）** | Track L2（触控/电池/USB/UFS）、Track P（`IOQcomPDC`）、Track S（`IOQcomSMMU` 含 `gpu-smmu`）、Track Q（`QUPv3`/`GeniI2C`/`SweetSynapticsTCM`）、Track G（`IOQcomGPIDMA`）与 Layer-3 `PSCI-0/1/1b/2a/2b` 全部实机闭环 |
| [时钟与 RPMh 总计划](CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md) · [C9-05 交付](clock-plan/C9-05-DELIVERY.md) | **✅ 已完结（`0203` 闭环）** | `C0`–`C6`/`C8`/`C9` 与第一层真实息屏（MDSS Core GDSC 真塌缩/冷重建）全部实机收口 |
| [GPIO IRQ 分批计划](GPIO-IRQ-IMPLEMENTATION-PLAN.md) | **✅ 已完结（归档）** | `TLMMGPIOController` 汇总中断与 `AGPIO` 延迟绑定均已实机闭环 |
| [电池实现计划](BATTERY-IMPLEMENTATION-PLAN.md) · [runtime3 充电](BATTERY-BASIC-CHARGE.md) | **✅ 主体已完结（`0227` 闭环）** | `runtime3` 充电、主动 100/500 mA USB51 ICL 限流、壁充自动 `HW_AUTO` 快充与 IRQ 风暴合并均已实机闭环 |
| [完整面板驱动 PD0–PD5](PANEL-FULL-DRIVER-PLAN.md) | **✅ 主体已完结（归档）** | `mode7` 管线重建、供电/DSI/PHY/PLL 生命周期与核心断电冷恢复均已实机闭环；原计划剩余零拷贝/翻页/Kickoff 已并入 `FRAMEBUFFER-PANEL-PLAN.md` 的 `D1–D4` |
| [早期 Adreno 640 调研（guacamole）](GPU-ADRENO640.md) · [IRQ/显示早期路线](IRQ-FRAMEBUFFER-PLAN.md) | **📦 历史归档** | 早期调研与总览，已被 [GPU-ADRENO640-NATIVE-PLAN.md](GPU-ADRENO640-NATIVE-PLAN.md) 与上述完结报告替代 |
| [构建指南](BUILD-GUIDE.md) · [云编译记录](CLOUD-BUILD-CIRCLECI.md) | **活跃** | 本地 Linux 3–15s 增量构建、CircleCI 构建、产物核对、单 `4.75g` 打包、`fastboot boot` 与日志提取 |
| [驱动架构](CURRENT-DRIVER-ARCHITECTURE.md) · [TLMM 清单](TLMM-CAPABILITIES-AND-GAPS.md) | **参考** | 驱动职责、硬件寄存器与接口边界 |
| [已知问题](BUGS.md) | **活跃** | 尚存问题与边界跟踪 |

## 按模块查阅（含历史验收证据）

- **GPU 与 Metal**：活跃主线见 [GPU-ADRENO640-NATIVE-PLAN.md](GPU-ADRENO640-NATIVE-PLAN.md)（`G0–G6`）；历史 `guacamole` 调研见 [GPU-ADRENO640.md](GPU-ADRENO640.md)。
- **无线与密钥持久化**：主线完结记录见 [WIFI-WCN3990-PLAN.md](WIFI-WCN3990-PLAN.md)（`W0–W7c`/`W8`）。
- **显示与面板**：完结记录见 [FRAMEBUFFER-PANEL-PLAN.md](FRAMEBUFFER-PANEL-PLAN.md)（`D1–D4`）；历史 Lineage 对照见 [全流程审计](PANEL-LINEAGE-FULL-FLOW-AUDIT.md)；各 `PANEL-D1-0121A*.md` 为历史阶段实机审计归档。
- **平台总线与功耗**：[平台演进计划（已完结）](PLATFORM-POWER-AND-SUBSYSTEM-PLAN.md)、[时钟总计划（已完结）](CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md)、[RPMh 完成 IRQ](PANEL-RPMH-COMPLETION-IRQ.md)、[SPMI 事务](SPMI-TRANSACTIONS.md)。
- **输入 / IRQ**：[按键](KEY-IRQ-HARDWARE-BASELINE.md)、[触摸](TOUCH-IRQ-HARDWARE-BASELINE.md)、[USB](USB-IRQ-HARDWARE-BASELINE.md)、[共享 Mux](MUX-IOSERVICE.md) 与 [Consumer](MUX-CONSUMERS.md)。
- **构建与补丁**：[ABI608](BOOTARGS-ABI-0121A14.md)、[构建指南](BUILD-GUIDE.md)、[云编译记录](CLOUD-BUILD-CIRCLECI.md)、[XNU 说明](../xnu/README.md)。

## 维护约定

1. 每次实机闭环优先更新 [STATUS.md](STATUS.md) 与对应计划状态，记录提交 SHA、内核/镜像/日志哈希。
2. 已完结或被替代的计划在索引与页首明确标明 `已完结` 或 `历史归档`，避免误导后续推进。
3. 设备 dump、序列号、内核/固件/Apple 产物与原始日志不入 git。
