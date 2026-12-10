# MH2LM 文档入口

更新：2026-12-10。目标设备是 LG G8X（`mh2lm` / SM8150）；`sweet` 与 `guacamole` 仅为继承来源，不能直接套用其机型参数或刷写命令。

## 核心入口与计划状态总览

| 文档 | 状态 | 说明 |
|---|---|---|
| [当前状态](STATUS.md) · [有效交接](../NOTES.md) | **活跃（最新 `0238`）** | 当前实机闭环基线（`D1–D4` 全完结 + `4.75 GiB` RAM 验证）、最新真环证据与待办 |
| [异核通信栈与 UFS 优化总计划](HETERO-IPC-AND-UFS-PLAN.md) | **🚀 活跃推进（当前 `U0`）** | 统一 `IOQcomUFS` 驱动重构/提速/多 LUN 写保护（`U0–U4`）、`IOQcomSCM` + 异核 IPC 栈 `SMEM→QMP→SMP2P→GLINK→QRTR→QMI`（`H0–H5`）与 `IOQcomPIL` / ADSP / MPSS 点亮（`P0–P4`） |
| [显示重构与零拷贝计划](FRAMEBUFFER-PANEL-PLAN.md) | **✅ 已完结（`0238` 100% 闭环）** | `F0–F3`/`PD0–PD5` 及 **D1（A/B 硬件翻页/60 Hz/`PP0_TX_DONE`）→ D2/D2b（100% 零拷贝直扫）→ D3（按帧 Kickoff）→ D4（Panic 恢复与收口）** 全部实机完结 |
| [平台低功耗与核心子系统计划](PLATFORM-POWER-AND-SUBSYSTEM-PLAN.md) | **✅ 已完结（`0234` 100% 闭环）** | Track L2（触控/电池/USB/UFS）、Track P（`IOQcomPDC`）、Track S（`IOQcomSMMU` 含 `gpu-smmu`）、Track Q（`QUPv3`/`GeniI2C`/`SweetSynapticsTCM`）、Track G（`IOQcomGPIDMA`）与 Layer-3 `PSCI-0/1/1b/2a/2b` 全部实机闭环 |
| [时钟与 RPMh 总计划](CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md) · [C9-05 交付](clock-plan/C9-05-DELIVERY.md) | **✅ 已完结（`0203` 闭环）** | `C0`–`C6`/`C8`/`C9` 与第一层真实息屏（MDSS Core GDSC 真塌缩/冷重建）全部实机收口 |
| [GPIO IRQ 分批计划](GPIO-IRQ-IMPLEMENTATION-PLAN.md) | **✅ 已完结（归档）** | `TLMMGPIOController` 汇总中断与 `AGPIO` 延迟绑定均已实机闭环 |
| [电池实现计划](BATTERY-IMPLEMENTATION-PLAN.md) · [runtime3 充电](BATTERY-BASIC-CHARGE.md) | **✅ 主体已完结（`0227` 闭环）** | `runtime3` 充电、主动 100/500 mA USB51 ICL 限流、壁充自动 `HW_AUTO` 快充与 IRQ 风暴合并均已实机闭环 |
| [完整面板驱动 PD0–PD5](PANEL-FULL-DRIVER-PLAN.md) | **✅ 主体已完结（归档）** | `mode7` 管线重建、供电/DSI/PHY/PLL 生命周期与核心断电冷恢复均已实机闭环；原计划剩余零拷贝/翻页/Kickoff 已并入 `FRAMEBUFFER-PANEL-PLAN.md` 的 `D1–D4` |
| [IRQ / 显示 / 日志 / 电源早期总路线](IRQ-FRAMEBUFFER-PLAN.md) | **📦 历史归档** | 早期四大目标总览，已被上述各专项完结报告与活跃 `D1–D4` 计划替代 |
| [构建指南](BUILD-GUIDE.md) | **活跃** | CircleCI 构建、产物核对、ABI608 打包、`fastboot boot` 与日志提取 |
| [驱动架构](CURRENT-DRIVER-ARCHITECTURE.md) · [TLMM 清单](TLMM-CAPABILITIES-AND-GAPS.md) | **参考** | 驱动职责、硬件寄存器与接口边界 |
| [已知问题](BUGS.md) | **活跃** | 尚存问题与边界跟踪 |

## 按模块查阅（含历史验收证据）

- **显示与面板**：活跃项见 [FRAMEBUFFER-PANEL-PLAN.md](FRAMEBUFFER-PANEL-PLAN.md)（`D1–D4`）；历史 Lineage 对照见 [全流程审计](PANEL-LINEAGE-FULL-FLOW-AUDIT.md)；各 `PANEL-D1-0121A*.md` 为历史阶段实机审计归档。
- **平台总线与功耗**：[平台演进计划（已完结）](PLATFORM-POWER-AND-SUBSYSTEM-PLAN.md)、[时钟总计划（已完结）](CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md)、[RPMh 完成 IRQ](PANEL-RPMH-COMPLETION-IRQ.md)、[SPMI 事务](SPMI-TRANSACTIONS.md)。
- **输入 / IRQ**：[按键](KEY-IRQ-HARDWARE-BASELINE.md)、[触摸](TOUCH-IRQ-HARDWARE-BASELINE.md)、[USB](USB-IRQ-HARDWARE-BASELINE.md)、[共享 Mux](MUX-IOSERVICE.md) 与 [Consumer](MUX-CONSUMERS.md)。
- **构建与补丁**：[ABI608](BOOTARGS-ABI-0121A14.md)、[构建指南](BUILD-GUIDE.md)、[XNU 说明](../xnu/README.md)。

## 维护约定

1. 每次实机闭环优先更新 [STATUS.md](STATUS.md) 与对应计划状态，记录提交 SHA、内核/镜像/日志哈希。
2. 已完结或被替代的计划在索引与页首明确标明 `已完结` 或 `历史归档`，避免误导后续推进。
3. 设备 dump、序列号、内核/固件/Apple 产物与原始日志不入 git。
