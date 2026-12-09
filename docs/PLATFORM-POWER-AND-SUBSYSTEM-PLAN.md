# MH2LM 平台低功耗与核心子系统驱动演进计划（L2 / PDC / SMMU / QUPv3 / GPI DMA）

> 创建日期：2026-12-08（基于 `0206` 真机基线；**全部轨道 L2 / P / S / Q / G 与第三层 `PSCI-2b` 已于 2026-12-09 在 `0234` 100% 实机闭环完结！**）。  
> 相关文档：[当前状态](STATUS.md) · [时钟系统实施计划](CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md) · [C8 状态集与 PM](clock-plan/08-pm-and-restore.md) · [C9-05 交付清单](clock-plan/C9-05-DELIVERY.md)。

---

## 0. `0207` 实机基线勘测结论（`P0 + S0 + Q0/G0`，260 读 / 0 写）

`0207`（内核 `dcc82e1` / `ab80c730…`，真环 `logs/sweetlog-0207-0.bin` `L640..L652`，同步通过 `--c8-04` 与 L1-3 回归 `rc=0`）已获得三大权威硅片事实，直接锁定后续实现约束：

1. **`P0`（PDC `0x0b220000`，已闭环）**：
   - `banks=0,0,0,0 enabled=0 writes=0`，`cfg p1=0x4 p6=0x4 p7=0x4`（在 `sweet_board_init` 时刻、SPMI 中断复用启动前全部禁用，pin 1 SPMI 与 pin 6/7 QMP USB3 LFPS RXTERM 极性均为 `0x4`）。
   - **结论**：硬件到达态非常干净，`P1 → P2` 可直接由 `IOQcomPDC` 接管并淘汰 `SweetSpmiInterruptMux.cpp` / `sweet_keys.c` 的 pin 1 硬编码。
2. **`S0`（`apps_smmu 0x15000000`，已闭环 — 关键约束！）**：
   - 硬件规格：`ID0=0x4c017e5e`（`94 SMR`），`ID1=0x60000038`（`56 CB`、4K 页、GR 半区 `0x80000`），`ID2=0x5555`（48-bit IPA/PA/VA），`sGFSR=0`。
   - **关键状态**：`sCR0=0x2b0406` —— **`CLIENTPD=0`（SMMU 全局已启用）且 `USFCFG=1`（bit 10，未匹配 Stream ID 直接触发 Fault）**。
   - **ABL 占有表（仅 6 条 SMR / 4 个 CB，`CB0..CB3` 必须永久保留禁止触碰）**：
     - `SMR[0]: 0x6a0/0 -> t0:CB0`，`SMR[1]: 0x6c0/0 -> t0:CB0`
     - `SMR[2]: 0x300/0 -> t0:CB1`（注意：ABL 侧可能是 UFS，真机 `0x100` 未命中）
     - `SMR[3]: 0x800/0x420 -> t0:CB2`（**MDSS Display**）
     - `SMR[4]: 0x140/0 -> t0:CB3`，`SMR[5]: 0x160/0 -> t0:CB3`（**USB0 / USB1**）
   - **空闲资源**：**`CB4..CB55` 共 52 个 CB、`SMR[6..93]` 共 88 条 SMR 100% 空闲**。
   - **目标流状态**：`qup2-se (0x7a3) = none`、`qup2-gpi (0x7b6) = none`。
   - **架构铁证**：因为 `USFCFG=1` 且 `0x7a3`/`0x7b6` 无 SMR，任何 `QUPv3_2` SE_DMA 或 GPI DMA 发起前**必须先由 Track S (`IOQcomSMMU`) 从 `CB4..CB55`/`SMR[6..93]` 分配并绑定域**，否则必触发 SMMU Fault。
3. **`Q0/G0`（GCC `QUPv3_2` 时钟门控，已测得门控真值 → 派生 `Q0b`）**：
   - `gcc m-ahb=0 s-ahb=0x80000002 s0=0x80004220 vote2=0 ahb-on=0 s0-on=0 writes=0`。
   - `GCC_QUPV3_WRAP_2_S_AHB_CBCR (0x1e008)` 与 `GCC_QUPV3_WRAP2_S0_CBCR (0x1e144)` 均为 `CLK_OFF=1`，`GCC_APCS_CLOCK_BRANCH_ENA_VOTE_2 (0x52014) = 0`。探测守卫安全跳过 `0xcc0000`/`0xc80000`/`0xc24000` 读操作，避免了总线 SError。
   - **架构铁证**：必须先完成 **`Q1`（在 `IOQcomGCC` 中接入 `QUPv3_2` 时钟投票 `0x52014` bit 1/2/4）**，再做 **`Q0b/G0b`** 只读读出 `SE17` `HW_PARAM_0/1`（确认 FIFO 熔断与 GPI/SE_DMA 模式）与 HLOS `GPII 1 (0x00c24000)` 固件就绪状态。

---

## 1. 背景与全局依赖关系

截至 `0206`，显示侧（第一层真实息屏：核心时钟停泊、`disp_cc_pll1` STANDBY、`MDSS Core GDSC` 真断电、显示 `ARC` 降压及亮屏冷重建）与 RPMh 时钟侧 `C8` 软件/PM-Plane 基础（`C8-01` SLEEP、`C8-02` WAKE、`C8-04` `IOQcomRPMhCC` 挂入 `gIOPowerPlane`）已全部实机闭环。

但要真正降低息屏与亮屏日常功耗、并逐步补齐 SM8150 平台核心底座驱动，当前源码审计确认存在以下 **5 条关键缺口**：

1. **第二层息屏外围耗电与后台空转（Track L2）**：
   - 触控 `SweetTouchPanel` / `sweet_touch_tcm.c` 息屏仅屏蔽 `GPIO122` 中断并挂起 worker（`no low-power/rail proof`），未让 Synaptics TCM IC 进入低功耗/断电态；
   - `sweet_usb.c`（USB30_PRIM GDSC / QUSB2 PHY / DWC3）与 `sweet_ufs.c` 无空闲停泊或链路休眠（H8/AH8），亦未接入 IOKit Power Plane；
   - `0206` 真机日志显示息屏窗口内 `xpcproxy` → `fairplayd.H2` / `bluetoothd` 反复拉起并伴随 `SWEET AKS` 调用，持续阻止 CPU 进入长空闲。
2. **PDC 中断唤醒控制器缺失（Track P）**：
   - `SweetSpmiInterruptMux.cpp`（`0x0b220000`）与 `sweet_keys.c` 仅硬编码操作 **PDC pin 1**（SPMI SPI 513，`0x10` bit1、`0x114` 极性 `4`），尚无统一 `IOQcomPDC` 单写者服务管理多唤醒源与极性/屏蔽。
3. **SMMU / IOMMU 驱动缺失（Track S）**：
   - `apps_smmu`（`0x15000000`，SMMU-500，`ID1=0x60000038`，4K 页）仅在 `SweetMDSS` / `sweet_display_probe.c` 中做 MDSS `SID=0x0800` / `CB2` 只读探测，`gpu_smmu`（`0x02ca0000`）仅在 `sweet_gpu.c` 做只读探测。
   - 缺少统一 `IOQcomSMMU` 驱动意味着任何新增 DMA 主设备（尤其是 **GPI DMA / QUPv3 SE17**、后续 GPU/USB/UFS）无法安全申请受控 IOVA/Bypass 域，且有误伤既有 CB2/固件槽位风险。
4. **QUPv3 / Serial Engine 总线驱动缺失（Track Q）**：
   - MH2LM Synaptics TCM 触控位于 `QUPv3_2` `SE17`（`0x00c80000`，`gpio55`/`gpio56`，I2C `0x20` 400 kHz）。
   - `SE17` 的 FIFO 接口在 SM8150 上已被硬件熔断关闭，当前 `sweet_touch_tcm.c` 只能用 CPU 软件 bit-bang I2C，每次触摸均占用 CPU 忙等。
5. **QUPv3 GPI DMA (GSI) 驱动缺失（Track G）**：
   - 若实机探测确认 `SE17` 禁用 FIFO 且仅支持 GSI/GPI DMA（或优先走标准 GPI DMA），则需先具备 `IOQcomSMMU` 提供的 DMA/IOVA 能力与 `IOQcomGCC` 的 `QUPv3_2` 时钟，再由 `IOQcomGPIDMA` 驱动 GSI 通道/事件环承载 `SE17` 硬件 I2C。

### 全局架构依赖图

```mermaid
flowchart TD
    L2_1["Track L2: 息屏外围止血<br/>L2-1 触控真休眠 · L2-2 后台止血 · L2-3 USB · L2-4 UFS"]
    P["Track P: IOQcomPDC (0x0b220000)<br/>统一唤醒中断单写者，淘汰 pin1 硬编码"]
    S["Track S: IOQcomSMMU (0x15000000)<br/>SMMU-500 单写者、CB 保护与 IOVA 域"]
    Q["Track Q: IOQcomQUPv3 / GeniSE (SE17 0x00c80000)<br/>QUPv3 时钟 + SE 总线 + 触控脱离 CPU bit-bang"]
    G["Track G: IOQcomGPIDMA (QUPv3_2 GSI)<br/>TRE/EV 环 + 中断 + 硬件 DMA 传输"]
    L3["第三层: 整机深度睡眠<br/>C8-03/05/06 + SweetCPU PSCI CPU_SUSPEND"]

    P --> L2_3
    P --> L3
    S --> G
    Q --> G
    G --> Q_TOUCH["触控切换硬件 SE17 DMA I2C"]
    L2_1 --> L3
    Q_TOUCH --> L3
```

---

## 2. 所有分卡共享的硬约束

沿用时钟计划验证过的工程纪律：
1. **单写者与零隐式回退**：每个 MMIO 硬件块（PDC、apps_smmu、QUPv3_2/SE17、GSI）只允许一个内核服务写寄存器；迁移完成后旧直写路径彻底退场。
2. **先只读勘测、后受控写**：任何新硬件块的第一张卡（`P0`/`S0`/`Q0`/`G0`）必须是 **0 写入的真机只读探测卡**，绝不凭其他机型的猜测值直接写寄存器。
3. **宿主 ASan/UBSan + 变异全杀 + ARM64 交叉编译 + 真机审计**：每张卡必须具备独立宿主测试、变异测试、CircleCI `require_marker`（禁止 `<<`）及真机日志双向门禁审计，所有控制台日志行严格 ≤ 254 B。
4. **不破坏既有实机闭环**：严守 `L1-1`～`L1-4`、`C0`–`C6`/`C9`、`C8-01`/`02`/`04`/`07` 全链零回归；绝不执行 `fastboot flash`，仅使用 `fastboot boot`。

---

## 3. 分轨道卡片清单

### Track L2：第二层息屏降功耗（最快见效，可率先启动）

| 卡号 | 标题 | 核心目标与边界 | 验收标准 |
|---|---|---|---|
| **L2-1** *(0208 已闭环)* | 触控息屏真低功耗与 Power Plane | 在 `sweet_touch_tcm.c` `quiesce()`/`resume()` 实现 Synaptics S3618 硬件 Deep Sleep（`CMD_DISABLE_REPORT 0x06` + `CMD_ENTER_DEEP_SLEEP 0x2c` / `CMD_EXIT_DEEP_SLEEP 0x2d`，零 `gpio54`/`59`/`152` 硬切），并将 `SweetTouchPanel` 接入 `gIOPowerPlane`。 | **0208 实机闭环**：`L174` `reg-conn=1 parent=IOPMrootDomain`；连续 3/3 轮深睡→唤醒（`enters=1..3`, `exits=1..3`, `result=0`），息屏零误报中断，两轮亮屏触摸滑动全绿（`hits=33 empty=0 late=0`），L1-3（2/2 轮）与 `C8-04` 全链零回归。 |
| **L2-2** *(0223 + 0227 已闭环)* | 息屏后台空转与电池中断风暴止血 | `0223` 实施电池 1 s IRQ 合并与 Mux 限频（日志 -80.1%）；`0227` 落地主动 SMB5 USB51 限流（100/500 mA）与壁充自动释放 `HW_AUTO`，彻底消除弱口 `usbin-uv` 中断源头。 | **0223/0227 实机闭环**：`battery-usbin-uv` 风暴从 `1,088` → **`0`**；PC USB 精准钳位 `100/500 mA`，壁充实测 `+625 mA` 快充；`PSCI-1b` D1 驻留提升 2.5× 至 `154.1 s`。 |
| **L2-3** *(0221..0231 全链已闭环)* | USB DWC3 标准 `IOService`、硬件 PHY 自动休眠与完整热插拔 | `L2-3a`（0221）：`IOQcomDWC3` 匹配 `/arm-io/usb-dwc3`（0 写快照、`gIOPowerPlane`）；`L2-3b`（0222）：`GUSB2PHYCFG/GUSB3PIPECTL.SUSPHY`；`0227..0231`：枚举电流联动、PM8150B VBUS ↔ QSCRATCH 会话同步、SM8150 DWC3 `ENDTRANSFER`/EP0 恢复及 DWC_usb31 §3.2.2 `SUSPHY|ENBLSLPM` `DEPCMD` 守卫。 | **0231 实机闭环**：连续 **4/4 次完整 USB 枚举（3/3 轮连续真实热拔插 `disc=1..3 -> configured (1) 500 mA`）**、壁充零杂散 `SUSPENDED`、零 `status 1`/零 `DEPCMD` 超时、`SUSPHY=1` 全程在线。 |
| **L2-4** *(0221 `L2-4a` + 0222 `L2-4b` 已闭环)* | UFS 轻量 `IOService` 壳与 UFSHCI 3.0 硬件 AH8 休眠 | `L2-4a`（0221）：`IOQcomUFSHCI` 0 写探测实证 `ver=0x300 CAP.AH8=1`；`L2-4b`（0222）：单寄存器写 `AHIT (0x18)` 开启 `150 ms` 硬件 Auto-Hibernate8（支持 `sweetufsah8=0` 与超时自动清零回退）。 | **0222 实机闭环**：`L692` `phase=ah8-enable result=0 ms=150 ahit=0->0xc96 ver=0x300 writes=1`，3.7 MB 连续落盘与 3 轮息屏/亮屏零超时/零 I/O 错误。 |

---

### Track P：PDC 中断唤醒控制器（`IOQcomPDC`，`0x0b220000`）

| 卡号 | 标题 | 核心目标与边界 | 验收标准 |
|---|---|---|---|
| **P0** *(0207 已闭环)* | SM8150 PDC 只读硬件基线探测 | 新增只读探测（0 写入），在真机快照 `0x0b220000` 全部 `IRQ_ENABLE_BANK` 与已知 pin（含 pin 1 SPMI、pin 6/7 USB3 LFPS RXTERM）的 `IRQ_i_CFG` 到达态。 | **0207 实机闭环**：`banks=0,0,0,0 enabled=0 cfg p1/6/7=0x4`，0 写入、0 扰动。 |
| **P1** *(0209 已闭环)* | `IOQcomPDC` 单写者框架与门控接口 | 建立 `IOQcomPDC` IOKit 服务与单写者门（全 126-pin SM8150 表、保留脚拒绝、按 SPI/pin 认领释放、5 档极性校验、200 次写后回读、0 写入启动）。 | **0209 实机闭环**：`L617` `SWEET PDC: planID=P1P2 phase=start result=0 base=0xb220000 pins=126 banks=0,0,0,0 enabled=0 reg-conn=1 parent=IOPMrootDomain writes=0`。 |
| **P2** *(0209 已闭环)* | 迁移 `SweetSpmiInterruptMux`（pin 1 / SPI 513）至 `IOQcomPDC` | 将 `SweetSpmiInterruptMux.cpp` 对 `0x0b220000` 的直接映射与 `0x10`/`0x114` 读写全部委托给 `IOQcomPDC`，同步移除 `sweet_keys.c` 的私有 PDC 映射。 | **0209 实机闭环**：`L625..L626` 委托 `spi=513 pin=1 owner=IOQcomPDC`，两文件零 `0x0b220000` 残留；真机实测 1,315 次按键/电池/充电/Type-C SPMI 中断全绿。 |
| **P3** *(0233 + 0234 已闭环)* | 扩展通用 PDC 唤醒 pin（TLMM Wakeup / 外围唤醒源） | 在 `IOQcomPDC` 内置完整 SM8150 72 项 TLMM GPIO→PDC 唤醒映射表与 USB3 LFPS `pin 6/7`，供 `TLMMGPIOController` 与 `IOQcomDWC3` 独立认领、查询与唤醒屏蔽控制。 | **0233/0234 实机闭环（Track P 5/5 收口）**：三方消费者 0 写独立认领同框运行：`IOQcomDWC3` `pin=6 spi=518`、`TLMM` 触控 `gpio122→pin=90 spi=602`、`sweet-spmi-mux` `pin=1 spi=513`，非法/保留脚明确拒绝。 |
| **P4** *(0209 已闭环)* | `IOQcomPDC` 接入 IOKit Power Plane | 按 `C8-04` 模板挂入 `gIOPowerPlane`，保留唤醒源白名单查询，为未来 `C8-05`/`C8-06` 整机睡眠提供唤醒源审计依据。 | **0209 实机闭环**：`L617` 实证 `reg-conn=1 parent=IOPMrootDomain`，拒绝外部 OFF，`--c8-04` 全链审计 `rc=0`。 |

---

### Track S：SMMU / IOMMU 驱动（`IOQcomSMMU`，`apps_smmu 0x15000000`）

| 卡号 | 标题 | 核心目标与边界 | 验收标准 |
|---|---|---|---|
| **S0** *(0207 已闭环)* | `apps_smmu (0x15000000)` 全表只读快照 | 0 写入扫描 `apps_smmu`：`ID0..ID2`、`sCR0`、`sGFSR`、全部 `SMR[n]`/`S2CR[n]`、`CBAR[k]`，并标注 MDSS/USB/UFS/`QUPv3_2` 映射态。 | **0207 实机闭环**：`94 SMR / 56 CB / sCR0=0x2b0406 (USFCFG=1)`，仅占 `CB0..CB3`/`SMR[0..5]`，**52 CB (`CB4..55`) 与 88 SMR 空闲**，`qup2-se`/`qup2-gpi` 均为 `none`，0 写入。 |
| **S1** *(0210 已闭环)* | `IOQcomSMMU` 单写者框架与预留槽位保护 | 实现 `IOQcomSMMU` 服务与保留槽位表：启动时 0 写入扫描并永久锁定固件/MDSS 已占 SMR/CB，建立空闲 SMR/CB 分配器与掩码重叠拒绝、只读故障诊断并接入 `gIOPowerPlane`。 | **0210 实机闭环**：`L620` `smr=94 res-smr=6 free-smr=88 cb=56 res-cb=4 free-cb=52 scr0=0x2b0406 gfsr=0 reg-conn=1 parent=IOPMrootDomain writes=0`，`--c8-04` 审计 `rc=0`。 |
| **S2** *(0211 已闭环)* | ARMv8 4K Stage-1 页表引擎（`IOQcomIommuDomain`） | 实现 4K 粒度 ARMv8 Stage-1 页表构建（39-bit L1/L2/L3、Device/Normal-NC/Normal-WB、map/unmap、OOM 原子回滚、空表回收与 CB 镜像）及显式 Bypass 域。 | **0211 闭环**：ASan/UBSan + 6/6 变异全杀，零泄漏，已编入 `0211` 真机内核（0 硬件写）。 |
| **S3** *(0214 已闭环)* | 首个受控客户端绑定与 Fault 隔离验证 | 在 `S0` 确认完全空闲的 `CB4`/`SMR[6..7]` 上执行受控上下文配置（64 位 `TTBR0` + `FSR_FAULT 0xc00001fe` 掩码）、回读校验与安全解绑，证明不干扰显示/UFS/USB 既有 DMA。 | **0214 实机闭环**：`L670`/`L672` `cb=4 asid=5 ttbr0=0x50000c5a94000 sctlr=0xc00167 gfsr=0 abl-intact=1 verify-unbind result=0 writes=28`。 |
| **S4** *(0214 已闭环)* | 为 `QUPv3_2 / GPI DMA` 提供受控 SMMU 域 | 绑定 `QUPv3_2` 对应 Stream ID（`0x07b6`/`0x07a3`）到 `IOQcomSMMU` 域，导出 DMA 缓冲 IOVA 分配/映射/同步/回收接口，作为 **Track G (`G2`)** 的直接前置。 | **0214 实机闭环**：`IOVA 0x100000..0x102fff` 承载 `G2` 真实 EV/TX/RX 环且零 SMMU Fault。 |
| **S5** *(0233 + 0234 已闭环)* | `gpu_smmu (0x02ca0000)` 多实例扩展 | 将 `IOQcomSMMU` 重构为按物理基址索引的多实例架构（`/arm-io/gpu-smmu` `qcom,sm8150-gpu-smmu`），加入 `GCC 0x00171000` 时钟门控 0 写预检与 `activateDeferredHardware()` 延迟激活接口。 | **0233/0234 实机闭环（Track S 6/6 收口）**：`apps-smmu (0x15000000)` 正常在线；`gpu-smmu (0x2ca0000)` 零写识别 `memnoc=0x80000221`/`snoc=0x80000001` 门控关闭并安全驻留 `clk-on=0 deferred=1 writes=0`，零 SError。 |

---

### Track Q：QUPv3 Wrapper 与 Serial Engine 核心驱动（`IOQcomQUPv3` / `IOQcomGeniSE`）

| 卡号 | 标题 | 核心目标与边界 | 验收标准 |
|---|---|---|---|
| **Q0** *(0207 + 0211 `Q0b` 已闭环)* | `QUPv3_2 (0x00cc0000)` 与 `SE17 (0x00c80000)` 只读硬件勘测 | `0207` 实证时钟门控；`0211` 经 `Q1` 开钟后只读实测 `wrap2` 与 `SE17` 硅片参数。 | **`0211` 实机闭环**：`wrap2 ver=0x10030000`、`SE17 fw=0x303`（I2C 固件 v0.3 已就绪）、`dma=0x1`、`hwp0=0x20102964`/`hwp1=0x20104900`（32-bit / 16-word FIFO）。 |
| **Q1** *(0211 已闭环)* | GCC `QUPv3_2` 时钟接入（`IOQcomQupClock`） | 单写者接管 `0x0011e000` + `0x00152000`（`0x52014` `M_AHB`/`S_AHB(HW_CTL)`/`S0`），与 `IOQcomGCC` 严格互不重叠并挂入 `gIOPowerPlane`。 | **0211 实机闭环**：`L622` 0 写启动，`L664` `vote2=0x16` 解锁 `s0=0x4220`，`L667` 逆序干净归零 `vote2=0 restored=1 writes=6`。 |
| **Q2** *(0217 已闭环)* | `IOQcomQUPv3` Wrapper + `IOQcomGeniSEDevice` 通用 SE 子节点框架 | 采用 ADT 驱动的 Wrapper + 通用协议驱动架构：`--qupv3-2` 在 `/arm-io/qupv3-2` 下挂 `se17-i2c` 子节点，`IOQcomQUPv3` 0 写启动挂入 `gIOPowerPlane`、发布 `IOQcomGeniSEDevice` 子 nub、委托 `IOQcomQupClock` 并提供 `selectGsiMode()`。 | **0217 实机闭环**：`L135` `wrap=2 base=0xcc0000 children=1 reg-conn=1 parent=IOPowerConnection writes=0`；`ADT_DISPCC` 逐字节不变。 |
| **Q3** *(0217 已闭环)* | 通用 `IOQcomGeniI2C` 硬件 I2C 协议驱动（对接 `G3` GPI DMA） | 零 SE17 硬编码，全参数来自 `IOQcomGeniSEDevice`；通过 `TLMMGPIOController` `AGPIO` 保存/切换/恢复 `gpio55`/`gpio56`（`func=1`），经 `IOQcomGPIDMA` 发起 400 kHz I2C `Config0 + Go + DMA Buffer` 读写事务并含错误恢复。 | **0217 实机闭环**：`L139` 0 写启动；`L2318` `open result=0 wrap=0x10030000 se-proto=3 fifo-dis=1 cb=4 smr=6,7`；`L2325` `probe result=0 addr=0x20 proto=1 tx=1 rx=4 mode=1 part="s3618-14.0.1" build=3106505 maxw=1024 clk=1 pin=1`。 |
| **Q4** *(0218 已闭环)* | 触控切换 `IOQcomGeniI2C(SE17)` 并下线 CPU bit-bang | `sweet_touch_tcm.c` 默认切至 400 kHz 硬件 `IOQcomGeniI2C` + `IOQcomGPIDMA`（保留 `sweettouchi2c=0` A/B 开关），并结合 `L2-1` 在息屏时自动 `park` 关通道、解绑 SMMU 并归零 `QUPv3_2` 时钟。 | **0218 实机闭环**：`L2310` `mode=geni-gpi-dma freq=400000 result=0`，3/3 轮息屏/亮屏 `park`/`unpark`（`clk=1 pin=1`）+ `hits=627 empty=0 late=0`，`--c8-04` 审计 `rc=0`。 |
| **Q5** *(0220 已闭环)* | ADT 驱动标准触控 `IOService`（零裸写 MMIO） | `IOQcomGeniI2C` 发布 `IOQcomGeniI2CDevice` 子 nub；新增纯 C++ `SweetSynapticsTCM` 匹配 `syna,tcm-i2c`，零 `ml_io_map`/零裸 TLMM/零裸 GICD/零 bit-bang/零硬编码引脚地址，经 `AGPIO` 与 `SweetTouchPanel` 协同。 | **0220 实机闭环**：`L135/L237/L247` 三层 ADT 0 写匹配，`L651` 旧 C 线程退让，`L2090` `phase=ready irq-via=panel-agpio`，2/2 轮 `L2-1`+`Q4G4`+`L1-3` 息屏/亮屏与 `hits=397 empty=0 late=0` 全绿。 |

---

### Track G：QUPv3 GPI DMA (GSI) 驱动（`IOQcomGPIDMA`）

| 卡号 | 标题 | 核心目标与边界 | 验收标准 |
|---|---|---|---|
| **G0** *(0207 + 0211 `G0b` 已闭环)* | `QUPv3_2` GSI (`0x00c00000` / HLOS `GPII 1 0x00c24000`) 只读勘测 | `0207` 实证时钟门控；`0211` 经 `Q1` 开钟后只读实测 HLOS `GPII 1`（绝不碰安全域 GPII 0/2）。 | **`0211` 实机闭环**：`ch0=0 ch1=0 ev0=0 irq=0 msk=0x7f glob=0`，HLOS `GPII 1` 全空干净就绪、零 SError。 |
| **G1** *(0211 已闭环)* | GSI TRE / Event 环与协议状态机（`IOQcomGpiRing`） | 实现标准 Qualcomm GPI DMA 编码器（DMA Buffer/Immediate/I2C Config0/I2C Go）、Event Ring 解码与 `STALE` 清洗、环回卷/满环哨兵与 6 态通道 FSM。 | **0211 闭环**：ASan/UBSan + 6/6 变异全杀，已编入 `0211` 真机内核（0 硬件写）。 |
| **G2** *(0214 已闭环)* | `IOQcomGPIDMA` 硬件通道引擎（依赖 `S4` + `Q1`） | 独揽 HLOS `GPII 1 (0x00c24000)`、接入 `IOQcomQupClock` + `IOQcomSMMU (S4)` + `IOQcomGpiRing` + `gIOPowerPlane`，实现 EV0 + CH0/CH1 完整 `Allocate → Start → Stop → Reset → Dealloc`。 | **0214 实机闭环**：`L623` 0 写启动挂入 `IOPMrootDomain`；`L674` `open result=0 cb=4 smr=6 ev=1 ch0=2 ch1=2 err=0 glob=0 gfsr=0`；`L676` `close result=0 dealloc=1 clk-rest=1 gfsr=0 writes=74`。 |
| **G3** *(0217 已闭环)* | `IOQcomGPIDMA` 双 SID（`0x07b6`/`0x07a3`）承载 `SE17` I2C 实机事务 | 同步绑定 `gpi_dma2` 环 SID `0x07b6` 与 `qupv3_2` 载荷 SID `0x07a3` 到 `CB4`（`SMR[6..7]`），通过 GPI TX/RX 双通道向 `SE17` (`0x20`) 发起真实 400 kHz I2C 读写事务。 | **0217 实机闭环**：`L2325` 一次读通 Synaptics S3618 `part="s3618-14.0.1" build=3106505 maxw=1024`，零 SMMU/GPI Fault，`clk=1 pin=1` 干净回收。 |
| **G4** *(0218 已闭环)* | GPI 通道锁步异常恢复与息屏停泊 | 对照 `gpi_terminate_all()` 实现 `STOP(0,1) → RESET(0,1) + CH_CNTXT 重编程 + 残留 EV 排空 → START(0,1)`、`pollEvent()` 分段等待、以及息屏安全停通道退时钟。 | **0218 实机闭环**：ASan/UBSan 故障注入 + 6/6 变异全杀；真机 3/3 轮息屏期间 `GPII 1`、`SMMU CB4/SMR[6..7]` 与 `QUPv3_2` 时钟完全静默。 |

---

## 4. 推荐分期执行顺序（兼顾“立刻降功耗”与“稳步搭底座”）

建议按 **四期** 稳步推进，每期均有可实机验证的明确收益：

1. **第一期（立刻降低息屏功耗 + 摸清硬件底牌）**：
   - ~~**`P0`（PDC）+ `S0`（apps_smmu）+ `Q0/G0`（QUPv3_2 时钟门控）**~~ —— **已于 `0207` 实机闭环**；
   - ~~**`L2-1`（触控息屏真休眠 + `SweetTouchPanel` Power Plane）**~~ —— **已于 `0208` 实机闭环**；
   - **`L2-2`（息屏后台空转止血）**（或顺势启动第二期 **`P1 → P2` `IOQcomPDC`**）。
2. **第二期（打通唤醒中断与外围息屏）**：
   - ~~**`P1 + P2 + P4`（`IOQcomPDC` 单写者 + `gIOPowerPlane` + 接管 `SweetSpmiInterruptMux` & `sweet_keys`）**~~ —— **已于 `0209` 实机闭环**；
   - ~~**`P3`（SM8150 72-GPIO/USB3 LFPS 通用 PDC 唤醒表与 `TLMM`/`IOQcomDWC3`/`SPMI` 三方独立认领）**~~ —— **已于 `0233–0234` 实机闭环（Track P 5/5 全部收口）**；
   - ~~**`L2-3a`（`IOQcomDWC3` 标准 `IOService`）+ `L2-4a`（`IOQcomUFSHCI` 0 写控制器壳与 `AH8=1` 实机实证）+ 平台控制器标准 ADT 化与零延迟触控**~~ —— **已于 `0221` 实机闭环**；
   - ~~**`L2-3b`（USB DWC3 双 PHY `SUSPHY` 自动休眠与挂起/断开跟踪）+ `L2-4b`（UFSHCI 3.0 `AHIT=150 ms` 硬件 Auto-Hibernate8）+ `SweetSynapticsTCM` `waitForMatchingService` 零轮询依赖**~~ —— **已于 `0222` 实机闭环**；
   - ~~**`L2-2`（息屏后台空转与 `battery-usbin-uv`/`battery-chgr` 高频风暴止血）**~~ —— **已于 `0223` 实机闭环（Track L2 100% 收口：`SWEET BATT` 降 96.4%、`SWEET MUX` 降 98.5%、总日志降 80.1%）**。
3. **第三期（打通 SMMU + QUPv3 + GPI DMA 硬件触控总线）**：
   - ~~**`S1`（`IOQcomSMMU` 单写者与 ABL 槽位保护）**~~ —— **已于 `0210` 实机闭环**；
   - ~~**`S2`（ARMv8 4K 页表）+ `G1`（GSI TRE/EV 环 FSM）+ `Q1`（`QUPv3_2` 时钟）+ `Q0b/G0b`（`SE17`/`GPII 1` 真机勘测）**~~ —— **已于 `0211` 实机闭环**；
   - ~~**`S3 + S4`（`IOQcomSMMU` 真机编程空闲 `CB4`/`SMR[6..7]` 绑定 `QUPv3_2` `0x7a3`/`0x7b6`）+ `G2`（`IOQcomGPIDMA` HLOS `GPII 1` EV0 + CH0/CH1 硬件通道全生命周期）**~~ —— **已于 `0214` 实机闭环**；
   - ~~**`Q2 + Q3 + G3`（ADT 驱动 `IOQcomQUPv3` + 通用 `IOQcomGeniI2C` + `IOQcomGPIDMA` 双 SID `0x07b6`/`0x07a3` 实机 400 kHz 硬件 GPI DMA I2C 读通 Synaptics S3618 `0x20` `IDENTIFY`）**~~ —— **已于 `0217` 实机闭环**；
   - ~~**`Q4 + G4`（`sweet_touch_tcm.c` 默认切换 400 kHz `IOQcomGeniI2C` 硬件 GPI DMA I2C、锁步通道恢复 + 息屏自动停 `GPII 1`/解绑 SMMU/退 `QUPv3_2` 时钟）**~~ —— **已于 `0218` 实机闭环（Track Q + Track G 全部收口）**。
   - ~~**`Q5`（三层 ADT 驱动的 `SweetSynapticsTCM` 标准 `IOService` 触控栈，零裸写 MMIO / 零硬编码引脚地址）**~~ —— **已于 `0220` 实机闭环**。
4. **第四期（冲刺第三层整机深度睡眠、充电/USB 完整化与 GPU SMMU）**：
   - ~~**`C8-03a`（Apps RSC DRV2/TCS 0 写只读勘测：8 槽 `0..7` 全空闲）+ `PSCI-0`（PSCI 1.1 `CPU_SUSPEND ext=1 osi=1` 只读发现）**~~ —— **已于 `0223` 实机闭环**；
   - ~~**`C8-03b`（经 `SweetAppsDoor` 编程 SLEEP `2..4`/WAKE `5..7` TCS）+ `PSCI-1`（`SweetCPU` 8/8 核真实 `PSCI_CPU_SUSPEND(0x1)` Retention 空闲休眠：53,083/53,083 次 0 错误、279.4 核·秒驻留）**~~ —— **已于 `0224` 实机闭环**；
   - ~~**`PSCI-1b`（8 核协同 L3 Cluster D1 Retention `0x01000011`：3,849 次成功、62.1 s 整簇休眠、良性 `DENIED` 保持激活）+ `C8-05`/`C8-06`（连续 3/3 轮息屏真装载 SLEEP/WAKE TCS + 亮屏干净回收，40.9 s 息屏窗口 8 核总休眠占比 82.0%）**~~ —— **已于 `0226` 实机闭环**；
   - ~~**电池主动 SMB5 USB51 限流控制（对齐 LineageOS `set_sdp_current` / `smblib_icl_override`：`settled` 3000→500/100 mA，PC `usbin-uv` 风暴 1,088→0，壁充自动释放 `HW_AUTO` 实测 `+625 mA` 快充）+ `IOQcomDWC3`/`sweet_usb.c` 枚举/挂起电流联动上报**~~ —— **已于 `0227` 实机闭环**；
   - ~~**`IOQcomRTC` 标准硬件只读 RTC + `fbcon`/`sweet_early` 差异滚屏 + VBUS→QSCRATCH 热拔插同步 + `SweetTouchPanel` 延迟匹配防抢占 + SM8150 DWC3 完整热插拔重枚举（`ENDTRANSFER` + `SUSPHY/ENBLSLPM` `DEPCMD` 守卫，4/4 连续枚举）**~~ —— **已于 `0228–0231` 实机闭环**；
   - ~~**`PSCI-2a`（Kryo 485 非引导核 `C4 rail-pc 0x40000004` 真掉电与暖启动恢复 `pe_reinit_fiq_warm` / `ClearIdlePop(FALSE)` / PoC 刷写：7/7 核 `20,526/20,526` 次真掉电暖恢复、158.15 核·秒、0 错误 + QTimer `0x17c20000`/`0x17c21000` 0-write 只读勘测 `acr0=0x3f` 全开放）**~~ —— **已于 `0232` 实机闭环**；
   - ~~**`S5`（`IOQcomSMMU` 多实例架构 + 时钟门控安全 `gpu-smmu @ 0x02ca0000` `deferred=1 writes=0`）+ `P3`（三方 PDC 唤醒 `pin 1` + `pin 6` + `pin 90` 全实机闭环）**~~ —— **已于 `0233–0234` 实机闭环（Track P 5/5 + Track S 6/6 全部收口）**；
   - ~~**`PSCI-2b`（常开 MMIO QTimer Frame 0 `0x17c21000` + GIC SPI 8 `INTID 40` 广播定时器开机 2 ms 实机自检 `lat-us=8` → 解锁 `cpu 0` C4 `mask=0xff` + 带定时器全核 C4 + 簇级 `D1+C4 0x41000014`：8/8 核 `889,742/889,742` 次真掉电暖恢复、`1,292.63` 核·秒占全空闲 96.0%、`cpu 0` `240,099` 次、簇级 `3,761` 次 / `62.55 s`、0 错误）**~~ —— **已于 `0234` 实机闭环！本演进计划全部卡片 100% 完结！**
