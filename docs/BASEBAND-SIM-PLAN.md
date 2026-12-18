# MH2LM 原生基带与 SIM 卡（SM8150 MPSS X24 / `IOQcomBaseband` / 原版 iOS 16 `CommCenter` / IPA v4.1 + GSI v2.0）总计划

> **状态**：🎉 **`B0`–`B7` 全主线 100% 实机闭环收官！（`0402–0406` 完成 VoLTE / IMS 双向通话信令与双向短信收发；`0407–0408` 完成 **`B7` 基带栈 IOKit 标准化与低功耗收口**：`IOQcomBaseband` 原生 ADT 匹配与对称子服务/网卡回收、清除全部 `sleepMsUnint`/`IOSleep` 隐藏轮询、IPA 迁移至 `IOWorkLoop` + `IOFilterInterruptEventSource`、PIL/IPA/Baseband 接入 2 态标准电源管理与非活跃 BCM 门控、单源 `IOQcomBasebandPolicy.h` 与 ADT 数据驱动 IPA/PIL 解析、WCN3990/ICNSS 低功耗状态机加固，并新增 `tools/sweet-power-check.py` 实时功耗/C4/温升检测工具，`LUN 4/5 disk-writes=0`）**
> **更新日期**：2026-12-18（v8 终版实机收官：记录 `B7` `0407–0408` 基带驱动 IOKit 标准化、低功耗状态机加固与实机功耗检测闭环）
> **当前基线**：`0408`（在 `0406` `B0–B6` 之上完成 **`B7` 架构标准化与低功耗收口**：① `KernelConfigTables.cpp` 新增 `IOQcomBaseband` personality 匹配 `/arm-io/baseband`（`baseband,n41`），移除 `IOQcomPIL` 手动 `ensurePublished()`，22 个 `AppleBaseband*` 子服务挂到 `IOQcomBaseband` 并补齐失败回滚/逆序 `unpublishChildServices()`/`detachBridge()` 与 `sweet_pdp_net_detach()`；② 彻底删除 `IOQcomIPA::sleepMsUnint()`（改用 `SweetRPMh::waitForExecutorReady`/`waitForSlot`/`waitForClockVote`/`waitForRegisterBandwidth` 与有界寄存器检查）与 `IOQcomPIL::waitForBootDeps()` 最后的 `IOSleep(20u)`（新增 `IOQcomGLINK::ensureEdgeReady()`），IPA 迁入 `IOWorkLoop` + `IOCommandGate` + 双 `IOFilterInterruptEventSource`，`IOQcomBaseband` IMS 定时器迁入 `IOTimerEventSource` 且所有 `setTimeoutMS` 移出 `fLock`；③ `IOQcomPIL`/`IOQcomIPA`/`IOQcomBaseband` 统一接入 2 态标准 `IOPMPowerState`（`PMinit`/`joinPMtree`/`registerPowerDriver`/`setPowerState`/`PMstop`），`IOQcomIPA` 非活跃时自动撤回 11 路 BCM + `CN0` 票据、`AppleBaseband` `StartDevice`/`StopDevice` 接入 `handleDevicePowerToggle()`；④ 新增纯逻辑头 `IOQcomBasebandPolicy.h` 消除重复频段/域偏好字面量，IPA `reg`/IMEM/SMMU SID/IOVA 与 PIL carveout 改为 ADT 数据驱动；⑤ 同步加固 `IOQcomWcn3990`（`fWantPowerSave` 期望态保留 + TIM IE 5 真实 `dtimPeriod` 解析 + `INACTIVITY_TIME=200ms`）与 `IOQcomICNSS`（拆分 `fDisplaySleeping`/`fPmSystemSleeping` 防互相覆盖），新增 `debug.sweet_batt`/`debug.sweet_cpu_idle`/`debug.sweet_wifi` 只读 sysctl 与可复用工具 `tools/sweet-power-check.py`。`0407–0408` 真机实测全绿：`services=22/22`、`flt=0/0`、`err=0/0`、静默期 `dGSI=0`、`Temp 24.75°C`、4G LTE `460-11` + IMS 全通）。
> **硬件与软件参考**：LG G8X 原厂 `sm8150-mh2lm_common.dtsi` / `sm8150.dtsi` / `pinctrl-sm8150.c`、本机 `lgg8x_backup/{modem_a,fsg,modemst1,modemst2}.bin`、已验证的 `iPhone10,3` (`D22AP` / `Mav17`) 原版 `CommCenter` 二进制、以及四仓实证工程经验：`ref/hotdog-linux-bringup`（同平台 **SM8150** 实机验证 IPA v4.1 / GSI v2.0 硬件映射与 PDC/MCFG `RFLM` 避坑）、`ref/OneiOS`（`AppleBaseband*` + `QMUX↔QRTR` + `0xe2`/`0x2c` + SMS 通知修复）、`ref/hakios-thyme` & `ref/hakios-alioth`（原版 iOS 16.5 `iPhone10,3` `CommCenter` 全套 IOKit / `coachz_bb_*` / `umi_bb_pending` / BlastDoor Sandbox / `Mav17` 固件布局 / 国内运营商与 VoLTE 经验）。

---

## 1. 架构总览与路线选型

### 1.1 为什么选择「原版 `CommCenter` + `AppleBasebandPCI` + `QMUX↔QRTR` 内核桥」

在 `0341` 中为了修复自动息屏，我们用 52 KB 的 `sweet-commcenter-stub` 承接了 `com.apple.commcenter.xpc`。若沿着用户态重写路线做完整蜂窝功能，需逆向并维护 **500+ 个未公开的 `com.apple.commcenter.*` XPC/Mach 协议**。

综合本机 `iPhone10,3` (`D22AP` / `Mav17` MDM9655) 原版 iOS 16.7.16 `CommCenter` 及 `OneiOS` / `hakios-thyme` / `hakios-alioth` 实机验证结论：

1. **原版 `CommCenter` 原生说标准高通 QMI**：链接 `/usr/lib/libQMIParserDynamic.dylib`，通过 IOKit 打开 **`AppleBaseband`**、**`AppleBasebandPCIControl`**、**`AppleBasebandPCIInterface`**（18 个通道，核心为 `pbl`/`sahara`/`qmux1`/`qmux2`）、**`AppleIPAppender`** 与 **`AppleBasebandPCIMAVPDPManager`**。
2. **`QMUX ↔ QRTR` 几乎 1:1 透传，但必须精准模拟少量苹果私有控制服务**：去掉 6 字节 QMUX 头后的 QMI SDU 与 SM8150 `IOQcomQRTR` 报文逐字节一致。内核只需在 `IOQcomBaseband` 中实现：
   - **`QMI CTL` (0x00)** 合成 + QRTR 端口池化复用 + **NAS 客户端多路复用**；
   - **苹果私有服务 `0xe2` (BSP 激活 + CarrierBundle 推送)** 与 **`0x2c` (RFS 9 秒看门狗)** 的本地精准应答（盲目回 `NOT_SUPPORTED` 会导致永久「仅限紧急呼叫」或每 9–22 秒循环重启基带！）；
   - **`WDA`/`WDS`/`QOS` 端点改写**：将 `CommCenter` 默认发出的 PCIe 端点 `{3, 4}`（或缺失 TLV `0x10`）透明翻译为 SM8150 集成 IPA 的嵌入式端点 **`{EMBEDDED=4, iface=1}`**。
3. **直通 BSD `pdp_ip0..3`（跳过假以太网/DHCP hack）**：配合 `IOQcomIPA`（SM8150 IPA v4.1 / GSI v2.0 + QMAPv4），数据帧直进原生 `IFT_CELLULAR` `pdp_ip0..3`，直接由原版 `CommCenter` + `configd` 管理路由与 DNS，原生支持中国移动 `CMCC_cn.bundle`（`46000`）、SIM/PIN、信号格、设置→蜂窝网络、关于本机 IMEI/ICCID、飞行模式、SMS 短信与原生 Auto-Lock，同时正式退役 `sweet-commcenter-stub`。

### 1.2 端到端系统架构

```text
+======================================================================================+
|  iOS 16.7.16 原版用户态 (退役 sweet-commcenter-stub，恢复原版 com.apple.CommCenter)  |
|  SpringBoard (信号格/运营商/Auto-Lock) | Settings (蜂窝/IMEI/ICCID) | Safari / SMS    |
|  Mav17 固件目录 (/private/preboot/<hash>/.../Mav17) | BlastDoor Sandbox 状态追踪     |
|                        |                           |                       |         |
|                com.apple.commcenter.* XPC          |              BSD Socket / DNS   |
|                        v                           v                       v         |
|        原版 CommCenter + AppleBasebandManager (libQMIParserDynamic.dylib)            |
+========================|===========================|=======================|=========+
                         | IOKit UserClients         | IOKit Channels        | BSD ifnet
                         | AppleBaseband +           | AppleBasebandPCI      | pdp_ip0..3
                         | AppleIPAppender +         | (pbl/sahara/qmux1/2)  | (Raw IP)
                         | MAVPDPManager             |                       |
                         v                           v                       v
+======================================================================================+
|  XNU 内核 — 新增模块化原生驱动 (100% C++ 单写者，零轮询，全套宿主机 ASan/变异测试)   |
|                                                                                      |
|  +----------------------------------------+   +-----------------------------------+  |
|  | IOQcomBaseband (B1–B2 控制面桥)        |   | IOQcomIPA (B3–B4 硬件数据面)      |  |
|  |  • AppleBaseband (45 selectors/DT属性) |   |  • IPA v4.1 MMIO (0x01E40000)     |  |
|  |  • AppleIPAppender + MAVPDPManager     |   |  • IPA SRAM (0x01E47000, 10 KiB)  |  |
|  |  • AppleBasebandPCIControl + 18 通道   |   |  • GSI v2.0 4通道 + SPI 432 中断  |  |
|  |  • Fake BHI PK-Hash + Sahara 0x15 吞包 |<=>|  • QMAPv4 封装/解封装             |  |
|  |  • QMI CTL + 端口池化 + NAS 多路复用   |   |  • QMI IPA(49:1↔513) / DPM / WDA  |  |
|  |  • BSP(0xe2) + RFS(0x2c) + 防重启守卫  |   |  • BSD pdp_ip0..3 (IPv4+IPv6)     |  |
|  |  • WDA/WDS/QOS 端点改写 {4,1} & 门控   |   +-----------------------------------+  |
|  +--------------------+-------------------+                    |                     |
|                       |                                        |                     |
|  ==================== | 已有 100% 实机闭环底座 (0256–0343) === | ==================  |
|  IOQcomQRTR (node=0) / IOQcomQMI / IOQcomGLINK (SPI 449) / IOQcomSMP2P (SPI 451)     |
|  IOQcomPIL (MPSS PAS 4 + ipa_fws PAS 15) / IOQcomModemServices (P3 RO EFS + TFTP RW) |
|  IOQcomSMMU (apps-smmu 0x15000000) / IOQcomGCC / SweetRPMh (BCM) / IOQcomQMP         |
+======================================================================================+
                         |                                       |
                         v                                       v
+======================================================================================+
|  SM8150 硬件 (LG G8X mh2lm)                                                          |
|  • 集成 Hexagon MPSS X24 LTE (0x8E000000/160 MiB, 46 QMI 服务已在线, 直管 UIM1/UIM2) |
|  • IPA v4.1 + GSI v2.0 (ipa_fws 0x99900000/64 KiB, gsi 0x99910000/20 KiB, SID 0x520) |
+======================================================================================+
```

---

## 2. LG G8X（`mh2lm` / SM8150）基带、SIM 与 IPA v4.1 硬件真值表

> 全部经 LG G8X 原厂 `sm8150-mh2lm_common.dtsi`、`sm8150.dtsi:3610-3715`、`pinctrl-sm8150.c:1748-1758`、`0256`/`0300` 实机日志及 `hotdog-linux-bringup`（同 SoC SM8150 实机验证 IPA v4.1 寄存器/SRAM/端点表）交叉核实。

| 项目 | LG G8X (`mh2lm`) 真值 | 现有底座状态 / 关键注意事项 |
|---|---|---|
| **基带形态** | **SM8150 集成 Hexagon MPSS (Snapdragon X24 LTE)**；外置 `pcie0` 禁用，无 MBA ELF 加载 | 纯 QTEE `PAS 4` 冷启动，`0256` 起默认 `sweetpil=3` 在线；固件 **`MPSS.HE.1.0.c4-00116-SM8150_GEN_PACK-1`**；**关键电源约束**（`hotdog` 实证）：MPSS 在线期间必须保持 `cx`/`mss` proxy 投票不提前释放，且确保无外设误挂 `SM8150_MSS` 电源域 |
| **MPSS 保留内存** | `pil_modem_mem` = **`0x8E000000`**, **`0x0A000000` (160 MiB)**（相对标准 SM8150 **+18 MiB**） | 已固化在 `IOQcomPIL.cpp:41`；开机默认 `DMS opmode=5`（LPM / shutting-down），零射频发射 |
| **IPA 固件保留内存** | `pil_ipa_fw_mem` = **`0x99900000`**, **`0x10000` (64 KiB)**，`PAS 15` (`"image/ipa_fws"`) | **⚠️ LG G8X 独有偏移**（`raphael` 为 `0x98700000`，`hotdog` 为 `0x99500000`）！`IOQcomPIL.cpp:45` 已预设 `0x99900000`；**关键实证（`hotdog`）**：SM8150 必须由 **AP 主动加载 `ipa_fws`**（`gsi-loader="self"`），让 modem 自加载会导致 `ipa-setup-ready` 永久挂死！ |
| **IPA GSI 固件内存** | `pil_ipa_gsi_mem` = **`0x99910000`**, **`0x5000` (20 KiB)** | **⚠️ LG G8X 独有偏移**（标准 SM8150 为 `0x98710000`） |
| **IPA v4.1 + GSI v2.0 MMIO** | 下游 DTS `ipa-base = 0x01E00000`（`+0x40000` 为核心寄存器），主线实机精确划分：<br>• **`ipa-reg`**：**`0x01E40000`** (`0x7000`)<br>• **`ipa-shared` (SRAM)**：**`0x01E47000`** (`0x4000`，硬件实际报告 **`0x2800` = 10 KiB**！)<br>• **`gsi`**：**`0x01E04000`** (`0x2C000`) | **⚠️ SRAM 踩坑（`hotdog`）**：映射 `0x2000` 会直接溢出 `IPA_MEM_MODEM` 与 `IPA_MEM_UC_EVENT_RING`，必须按 `0x2800`（23 个非空段，省略零长度 `AP_HEADER`）初始化并在段间写 `0xdeadbeef` canary！<br>**⚠️ IPA v4.1 ≠ v4.2 寄存器偏移**：`IDLE_INDICATION_CFG=0x220`、`HOL_BLOCK_TIMER=0x830`（32-bit 单域）、`FILTER_ROUTER_HSH_CFG=0x85c`、`FILT_ROUT_HASH_FLUSH=0x14c` |
| **IPA v4.1 端点与 GSI 通道** | EE=0（AP）：`AP_COMMAND_TX` (**ep 5 / ch 4**)、`AP_LAN_RX` (**ep 10 / ch 5**)、`AP_MODEM_TX` (**ep 2 / ch 3**, QMAP+filter+csum)、`AP_MODEM_RX` (**ep 11 / ch 6**, QMAP+aggr 8K)<br>EE=1（Modem）：`MODEM_COMMAND_TX` (ep 4/ch 1)、`MODEM_LAN_RX` (ep 14/ch 4)、`MODEM_AP_TX` (ep 3/ch 0)、`MODEM_AP_RX` (ep 13/ch 3) | `hotdog` SM8150 实机验证表（`ipa_data-v4.1.c`）；QSB 限额 DDR `{12r, 8w}` / PCIe `{12r, 4w}`，`modem_route_count = 8` |
| **IPA / GSI 中断与 SMEM** | `ipa-irq` = **GIC SPI `311` (INTID `343`, EDGE_RISING)**；`gsi-irq` = **GIC SPI `432` (INTID `464`, LEVEL_HIGH)**；**`SMEM_IPA_FILTER_TABLE` = item `497` (`0x9000` B)** | `B3` 加入 `/arm-io/ipa` ADT，真 GICv3 硬中断（零轮询）；**关键顺序（`hakios.mpss.c`）**：`SMEM 497` 分配 + `SMP2P "ipa"=3` + IPA SRAM/资源组初始化必须在 MPSS 依赖前完成 |
| **IPA SMMU (`apps-smmu`)** | `ipa_smmu_ap`：**SID `0x520` / mask `0x0`**（IOVA `0x20000000..0x60000000` + **LG IMEM `0x146BD000 / 0x2000`** + `dma-coherent`）<br>`ipa_smmu_uc`：**SID `0x522` / mask `0x0`**（IOVA `0x40400000..0x60000000`） | **⚠️ LG IMEM 差异**：LG G8X `sm8150.dtsi:3691` 为 **`0x146BD000`**（非 `hotdog` 的 `0x146A8000`）！**⚠️ SMMU 约束**：必须每个 SID 单独写 `mask=0` 的 SMR（Hypervisor 拒绝合并 mask），统一经 `IOQcomSMMU` 分配 |
| **IPA 时钟与 RPMh BCM** | `RPMH_IPA_CLK`（`100 MHz`）+ `IOQcomGCC` IPA 时钟/复位 + AOP QMP + RPMh BCM（`MC0`, `SH0`, `SH2`, `SH5`, `SN0`, `SN1`, `ACV`；SVS2 内存 600 MB/s、IMEM 350 MB/s、CFG 40 MB/s） | 严格走单写者 `IOQcomGCC` / `SweetRPMh` / `IOQcomQMP` |
| **SMP2P `"ipa"` 位定义** | MPSS edge (`<in=435, out=428>`, SPI 451)，entry `"ipa"`：<br>AP→Modem：bit `0` = `clock-enabled-valid`，bit `1` = `clock-enabled`（置 `3`）<br>Modem→AP：bit `0` = `clock-query`，bit `1` = `setup-ready` | 复用已有 `IOQcomSMP2P`，绝不重复建边 |
| **已在线 MPSS QMI 服务** | 46 个服务开机即在线（`node=0`）：`WDS (1:1@61)`, `DMS (2:1@72)`, `NAS (3:1@57)`, `QOS (4:1@62)`, `WMS (5:1@67)`, `AUTH (7:1@64)`, `AT (8:1@65)`, `VOICE (9:2@56)`, `CAT (10:2@58)`, `UIM (11:1@59)`, `PBM (12:1@55)`, `LOC (16:2@76)`, `SAR (17:1@37)`, `WDA (24:1@23)`, `PDC (34:1@41)`, `DSD (42:1@71)`, `IMSS (47:1@60)`, **`IPA Q6 (49:513@31)`**, **`DPM (55:513@45)`** 等 | `B0` 立即可通过 `IOQcomQMI` 对 `DMS`/`UIM`/`PDC`/`NAS` 做只读探测 |
| **SIM / UIM 硬件控制** | `UIM1 (gpio109..112)`、`UIM2 (gpio105..108)`、`uim_batt (gpio113)` 与 PMIC UIM LDO **全由 MPSS 直管**（`gpio48` 是 microSD 检测，非 SIM） | **APPS 侧零 GPIO/LDO 驱动需求**！当前开发机为美版 AT&T 单卡 SKU（`LM-G850UM`, `m2_att_u.dig`），国际版 `LM-G850EMW` 为双卡，代码统一按 `UIM_GET_CARD_STATUS (0x002f)` + `GET_SLOT_STATUS (0x0047)` 动态适配 |
| **固件、MCFG 与 EFS 存储** | `LUN 4 modem_a`（RO FAT：`image/modem.*`, `image/ipa_fws.*`, `image/modem_pr/mcfg/configs/mcfg_sw/...`）；`LUN 5`（`modemst1`/`modemst2`/`fsg`/`fsc` 6,272 KiB RAM 只读快照 + `assignMem(HLOS\|MSS_MSA)`） | **绝对红线**：`LUN 4/5` 保持 `disk-writes=0`；**⚠️ TFTP 关键发现（`hakios.mpss.c`）**：MPSS 会把处理后的 MCFG 写入 `/readwrite/mcfg.tmp` 和 `/readwrite/mcfg_sw*` 再读回，**当前 `IOQcomModemServices` 仅有 2 × 64 KiB scratch 且拒收未知选项，必须在 `B0` 扩充为 `>= 8` 槽 × 1 MiB RAM 写回缓存并修通全部 TFTP 选项！** |

---

## 3. 四仓审计提炼的 10 个致命踩坑（提前前置到对应阶段）

以下每一条均在 `OneiOS` / `hotdog-linux-bringup` / `hakios-thyme` / `hakios-alioth` 的真实设备上复现并定位根因，提前纳入本计划直接规避数周试错：

1. **SM8150 缺激活 MCFG 上线必触发 `RFLM` Watchdog 崩溃**（`hotdog` 实证）：MPSS 在**插有 SIM 卡但未激活软件 PDC/MCFG** 时切 `DMS online`，必挂 `RFLM@qsf_hl_seq.c Assertion (rflm_qlnk_ls_retry_cnt < 2)`！→ **`B0` 必须先查 `PDC_GET_SELECTED_CONFIG (0x0022)`（带 SM8150 必需的 `Subscription ID` TLV：`0x22`/`0x23`/`0x26` 用 `TLV 0x11=u32(sub)`，`0x27` 用 `TLV 0x12=u32(sub)`）**，确认 EFS 是否已有常驻激活 MCFG，若无则在切 `online` 前从 `modem_a` 按 ICCID/MCC/MNC 加载匹配 MBN（如 CMCC / Commercial）。
2. **缺 `AppleIPAppender` + `AppleBasebandPCIMAVPDPManager` 导致 `CommCenter` 启动即 SIGSEGV**（`alioth`/`OneiOS`）：`ApplePDPHelperInterface::getInstance()->enableMetadataTrailer()` 无空指针检查！→ **`B1` 必须同步发布 `AppleIPAppender`（selector 0..20）与 `AppleBasebandPCIMAVPDPManager : AppleBasebandPCIPDPManager : AppleBasebandPCIPDPManagerBase`**。
3. **`AppleBasebandPCIInterface::matchPropertyTable()` 必须重写**（`OneiOS`/`alioth`）：`libIOABP` 把 `ABPInterfaceProtocol` 放在顶层匹配字典，默认实现会忽略未知键导致所有通道（`qmux1`/`qmux2`/`pbl`/`sahara`）全部绑死到第一个发布的通道！→ **`B1` 重写双版本 `matchPropertyTable()` 精确比对 `ABPInterfaceProtocol` 与 `ABPInterfaceUnit`**。
4. **`BSP (0xe2)` + `RFS (0x2c)` 缺失会导致永久「仅限紧急呼叫」或 9–22 秒循环重启**（`OneiOS`/`alioth`）：
   - `BSP 0xb00c` 激活指示必须携带 **`TLV 0x15=1`（`ActivationMode=kDisabled`，iOS 16 数据拨号硬前提！）** + 嗅探到的 **`0x42` ICCID（10B BCD 读序）** + **`0x43` IMSI（8B BCD 读序，跳过首 parity nibble！）**，否则 `CommCenter` 报 `"BB activated, but there is no SIM"` 且拒绝加载 `CMCC_cn.bundle`；
   - `BSP 0xa000` 必须逐片接收 CarrierBundle 推送并在尾片发送 **`0xa001` 完成指示**（否则 12–22 s 重启）；
   - `RFS 0x2c:0x0020` 必须回复 `NO_EFFECT` + **`TLV 0x11 = u32(0x1f)`（"Nothing to sync"）**（否则 9 s 看门狗重启）。
5. **NAS 客户端耗尽 + 端口复用 `SIGTRAP` + 队列溢出**（`OneiOS`/`thyme`/`alioth`）：`CommCenter` 并发开 9–18 个 NAS 客户端（超 MPSS 上限），复用端口若收到旧源包会触发 ABM ASSERT `SIGTRAP`，且开机突发 NAS 指示会打爆 64 槽队列引发 25 s `ATCS_TIMEOUT`。→ **`B1` 直接落地：QRTR 端口池化 + 严格校验 `(src_node, src_port)` + NAS 多路复用（每卡 1–2 上游端口）+ 通道队列 `>= 1024` + `CTL_SYNC` 仅回响应绝不发指示**。
6. **防 `CommCenter` 重启循环四件套**（`umi_bb_pending.h` / `OneiOS`）：
   - `AppleBaseband` 初始化 **`gManagerState = 3`（stopped，绝非 `0`）**；`PowerOnModem` 严格区分入参 `0`（关）与 `1`（开）；绝不用 `0xe3ff8100` 发普通链路状态（那是 PCI 报错回调）；
   - 8 s 在途 QMI 超时兜底（回 `QMI_ERR_INTERNAL`）；`DMS 0x002e` `reset(4)`/`shutdown(5)` 改写为 `LOW_POWER(1)`；软复位时主动 `WDS Stop` 清理残留数据会话；
   - `WDS Start Network (0x0020)` 返回 3GPP/MobileIP 失败时主动合成 **`WDS 0x0022` 指示**（避免 `CommCenter` 傻等 360 s）；本地应答 `WDS 0x28` profile 255（避免手改 APN 触发 12 s 重启循环）、`PDC 0x27` 刷新、`UIM 0x6e`、`NAS/WDS 0x555b`。
7. **`Mav17` 固件解压目录 + BHI 未熔断默认 PK Hash + Fake Sahara**（`alioth`/`OneiOS`）：`iPhone10,3` 的 `BBUpdater` 会检查 `/usr/local/standalone/firmware/Baseband/Mav17/` 与 `/private/preboot/<BOOT_MANIFEST_HASH>/usr/local/standalone/firmware/Baseband/Mav17/` 下的 `Info.plist` + `*.mbn`，并读 `pbl` 寄存器 4（**必须回未熔断默认 PK Hash**）且等待 `sahara` 拉取 `0x15` SBL1 镜像。→ **`B1`/`B2` 一次配齐**。
8. **IPA v4.1 必须在 MPSS 依赖前完成初始化 + `INSTALL_FILTER_RULE` 偏移 168**（`hakios.mpss.c` / `hotdog`）：`SMEM 497`、`SMP2P "ipa"=3`、AP 侧加载 `ipa_fws` (`PAS 15`)、SRAM `0x288..0x2800` 清零与 canary、资源组 min/max、4 条 GSI 通道与空表立即命令均须就位；GSI 命令等待设 **1 s 超时** 防 SSR 死锁；QMI `IPA 0x23` 规则 ID 必须从 173 字节结构的**第 168 字节**提取回填；先经内部客户端完成 **`DPM Open Port (0x2f:0x20)` + `WDA Set Data Format (0x1a:0x20)`（Embedded `{4,1}`, Raw IP + MAPv4）** 再放行 `CommCenter` 绑定。
9. **iOS 16 `BlastDoor` 短信解析需要 `sandbox_check(pid, NULL, 0) == 1`**（`alioth` `kern_minimac.c`）：当前本仓 `sweet_amfi.c` 的 `sweet_sandbox_syscall` 统一返回 `0`（未沙盒化），会导致 `BlastDoor` 拒绝解析收到的短信！同时 `/private/var/mobile/Library/Preferences/com.apple.imdsmsrecordstore.plist` 若缺 `kIMDPersistenceLastBuild`（`OneiOS` 补丁 `0131`），短信虽入库但**不弹窗不响铃**！→ **`B5` 同步修复这两项**。
10. **国内运营商（中国移动 `46000`）与 VoLTE 现实边界**（`thyme`/`alioth`/`hotdog`）：
    - 中国移动 `46000` 由 iOS 16 原生 **`CMCC_cn.bundle`** 开箱支持（数据与短信无需魔改 bundle）；
    - 国内多地已退网 3G/2G，中国移动实际通话往往依赖 **VoLTE / IMS**（需要独立 IMS `pdp_ip` + `WDS 0x5561` IPv6 DAD 合成 + `IMSRTP 0x28`/`AUDIO 0xe1` 5 ms 延迟应答 + `VOICE DialCall` `CALL_TYPE_VOICE_IP_V02` TLV `0x10/0x18/0x19` + `umi_vops=1`）；计划在 `B6` 中清晰区分 CSFB 与 VoLTE/IMS 路径，并与后续 ADSP 音频子系统衔接。

---

## 4. 核心架构原则与安全红线

1. **100% 原生 XNU C++ 单写者架构**：
   - 所有底层资源走现有单写者驱动（`IOQcomQRTR` / `IOQcomQMI` / `IOQcomPIL` / `IOQcomSMP2P` / `IOQcomSMMU` / `IOQcomGCC` / `SweetRPMh` / `IOQcomQMP`），绝不旁路裸写硬件。
   - **纯逻辑与 IOKit 壳解耦**：借鉴 `coachz_bb_*.h` / `umi_bb_pending.h` 的纯逻辑模块化拆分（`IOQcomBasebandControl.h` / `IOQcomBasebandQmux.h` / `IOQcomBasebandData.h` / `IOQcomBasebandSahara.h` / `IOQcomBasebandPending.h` / `IOQcomIpaProtocol.h` / `IOQcomIpaQmap.h`），确保所有协议状态机脱离内核直接跑**宿主机 ASan/UBSan + 变异全杀测试**。
2. **零 `IOSleep()` 轮询、无持锁回调死锁**：
   - 全程事件驱动（`IOQcomServiceReady.h` + QRTR 回调 + GICv3 SPI 311/432 真中断）；**严禁持有桥接互斥锁时调用上层投递回调**（防止与写路径锁序反转死锁，必须先入队解锁再 flush）。
   - `SWEET` 日志保持 `<= 254` 字节单行上限，热路径无门控不打印。
3. **存储与出厂校准绝对安全（零写 LUN 0/4/5）**：
   - **严禁写入 UFS LUN 5（`fsg`/`modemst1`/`modemst2`/`fsc`）或 LUN 4（`modem_a`）**（保持 `disk-writes=0`）。TFTP `/readwrite/*` 仅落盘在内核 RAM 写回缓存；若 `B5` 确需跨重启保留个别 EFS 项，仅允许存放在 `/private/var/` 独立叠加文件。
4. **严格使用 LG G8X 真值与分级开关**：
   - 保持 `ADT_DISPCC` 字节不变，绝不照抄 `raphael`/`hotdog` 偏移（紧盯 LG `0x99900000`、`0x99910000`、`0x146BD000`）；
   - 启动开关（保持 `unixnu.toml` boot-args `<= 607` B）：
     - `sweetbb=0`（关闭，一键回退） / `1`（`B0` 只读侦察） / `2`（`B1–B2` SIM + 控制面 + WDS 门控） / `3`（`B4+` 完整控制面 + 数据面）；
     - `sweetipa=0`（关闭） / `1`（`B3` 底座 + QMI 干跑） / `2`（`B4` 完整 GSI + `pdp_ip0..3`）；
   - 全程仅用 `fastboot boot`，每阶段验收 **Wi-Fi / GPU 60 Hz / Display+Auto-Lock / 快充 / `PSCI-2b` C4 > 92% 零回退**，且 `0 [ERROR]`。

---

## 5. 分阶段里程碑（`B0` → `B6`）

### 5.1 里程碑总览

| 阶段 | 核心目标 | 里程碑关键产出品 | 实机验收硬指标 | 状态 |
|---|---|---|---|---|
| **`B0`** | 只读 QMI 侦察（IMEI/SIM/PDC MCFG）+ TFTP RAM 写回缓存升级 | 只读探测 `DMS`/`UIM`/`PDC (含 TLV 0x11)`/`NAS`；`IOQcomModemServices` TFTP 升级至动态 RAM 写回缓存 + 选项修复 + SSR 回收（`49bc4bc5`）；核查 `modem_a` MBN 与 LG `imeiprot` 边界 | 完成 0 射频发射只读勘测，确认 `LUN 4/5 disk-writes=0`、TFTP 写回与 SSR 回收闭环、并定位美版 AT&T `LM-G850UM` `simlock_task` 与频段校准边界 | ✅ 已闭环（`0344–0360a`） |
| **`B1`** | `IOQcomBaseband` 完整控制面内核桥（暂不切用户态） | `AppleBaseband`（`"baseband"` + DT 属性 + `gManagerState=3`）+ `AppleIPAppender` + `MAVPDPManager` + `AppleBasebandPCIControl` + 18 通道（重写 `matchPropertyTable` + 1024 队列）+ Fake BHI/Sahara + `QMUX↔QRTR`（端口池化/源校验/NAS 复用/`BSP 0xe2`/`RFS 0x2c`/8s 守卫/WDS 门控） | `sweetbb=2` 下 22 个 IOService 零错发布；宿主机 ASan/UBSan + `14/14` 变异全杀；现有子系统零回退 | ✅ 已闭环（`0361` / `01c787f5`） |
| **`B2`** | 原版 iOS 16 `CommCenter` 上线 + 退役 Stub + SIM/4G LTE 驻网闭环 | `/baseband` ADT + `Mav17` 11 份 `.bbfw` 双路径部署 + `launchd` 恢复原版 `CommCenter`（退役 `sweet-commcenter-stub`）+ LG `QMI_VSS_COMMON (800:0x0602)` 解锁 USIM `READY` + `dms-exit5` / `nas-data-centric`（`PS_ONLY+DATA_CENTRIC`, `TLV 0x17=0`）+ 11 个 AT&T 硬件校准 LTE 频段守护 + `QRTR DEL_CLIENT` 止漏 + Apple `>=0x80` TLV 剥离 + WDS `ESM #33` 防空转门控 | 实机 `0390` 自动驻留**中国电信 `460-11`（LTE B3, `reg=1 tac=0x9c72 RSRP -86~-88 dBm`）120s 6/6 稳态通过**；控制中心显示**「中国电信」**、关 Wi-Fi 显示 **`4G`**、设置→蜂窝网络完整呈现；原版 `CommCenter` 0 崩溃、0 崩溃 SSR；息屏 3 分钟 **`25.25 °C`** / 电脑 USB **`+321~+370 mA`** / `PSCI-1` `98.4%` / `PSCI-2` C4 `89.8%`；7 套宿主机测试全绿（详见 §5.3 已知边界） | ✅ 实机闭环（`0390`） |
| **`B3`** | SM8150 IPA v4.1 底座（前置于 MPSS 依赖 + `ipa_fws PAS 15` + BCM/SMMU + GSI v2.0 + QMI IPA/DPM/WDA） | `/arm-io/ipa` ADT（LG 真值）+ `IOQcomIPA` + `SMEM 497 (8192 B)` + `SMP2P "ipa"=3` + `SweetRPMh` 11 路 IPA BCM（`IP0` SVS2 `voteY=3125` + `CN0`）+ `apps_smmu` 独立 `mask=0` SMR `0x520`/`0x522` + LG IMEM `0x146BD000` + `ipa_fws PAS 15`（`0x99900000`）+ 10 KiB SRAM/canary + 4 条 AP GSI 通道 + 5 条立即命令（SPI 432）+ 双向 QMI `IPA (0x31)`/`DPM (0x2F)`/`WDA (0x1A)` + `QMP ipa_pc=1` | 实机 `0396` 全绿：`ipa_fws` `rc=0`、`ver=0x8030300`、`sram=0x2800/0`、`gsi=0x1`、`ch=0xf`、`imm=5`、`uc=1`、`pc=1`、`cb=5 flt=0/0`、`i20=3 i21=1 i22=1 i35=1 i23=3/57 dpm=1 wda=1 err=0/0`（含 2 次 MCFG SSR 自动重协商），0 `ipa_dl_opt` 崩溃，无看门狗重启 `fastboot`，4G LTE `460-11` `reg=1`；10 套宿主机 ASan/UBSan + 变异全杀 | ✅ 实机闭环（`0396`） |
| **`B4`** | GSI v2.0 硬件环 + QMAP + BSD `pdp_ip0..3` 4G LTE 蜂窝上网 | GSI TX/RX 环（SPI 432 真中断 + 1 s 命令超时）+ QMAP 多路复用 + `WDS`/`QOS`/`WDA` `{4,1}` 改写 + IPv4/IPv6 独立 WDS 追踪 + BSD `pdp_ip0..3`（双协议 plumber）+ 放开 WDS 门控 | 关 Wi-Fi 后状态栏显示 **`LTE`/`4G`**，**Safari 经 `pdp_ip0` 正常解析 DNS 与浏览网页（IPv4/IPv6）**、Wi-Fi ↔ 4G 自动无缝切换、10,000+ 帧 0 SMMU fault / 0 DMA 泄漏 | 📋 下一步（待开始） |
| **`B5`** | SMS 短信（含 BlastDoor Sandbox & 通知修复）+ 息屏功耗闭环 + MPSS SSR 自愈 | `sweet_amfi.c` 补齐 `sandbox_check(pid, NULL, 0)` 状态追踪 + `imdsmsrecordstore.plist` `kIMDPersistenceLastBuild` 修复 + `WMS` 短信验收 + 息屏 QMI Indication 抑制 + `IOQcomPIL`/`ICNSS`/`IPA`/`Baseband` 联合 SSR + EFS 叠加层评估 | 真实中国移动短信收发正常（含弹窗与提示音）；插卡 4G 长息屏 **`PSCI-2b` C4 > 92%**；MPSS 崩溃可干净自愈且不拖死 Wi-Fi | ⬜ 待开始 |
| **`B6`** | 语音通话信令验收（CSFB / VoLTE IMS 信令，音频通路衔接后续 ADSP 计划） | 区分现网 CSFB 与中国移动 VoLTE（IMS `pdp_ip` + `WDS 0x5561` + `IMSRTP`/`AUDIO` 5 ms 应答 + `VOICE` IP 呼叫 TLV + `umi_vops`）+ `callservicesd` 联调 | 拨号呼出接通计时、来电振铃与正常挂断信令全通（通话声音通路移交后续 ADSP Slimbus/WCD9341 音频计划） | ⬜ 待开始 |

---

### 5.2 各阶段详细实施要点

#### `B0`：只读 QMI 侦察（IMEI / SIM / PDC MCFG）+ TFTP RAM 写回缓存升级
1. **升级 `IOQcomModemServices` TFTP 写回缓存与选项解析**（`dxb/xnu/iokit/Kernel/arm/IOQcomModemServices.{h,cpp}`）：
   - 核查并打印此前导致 `readwrite/mcfg.tmp` 报错 `unknown-opt` 的具体选项名（如 `timeout`/`do_unlink`/`truncate` 等），按 RFC 2347 正确支持高通扩展并安全忽略无需回执的未知选项；
   - 将当前 2 × 64 KiB scratch 升级为 **`>= 8` 槽动态 RAM 写回缓存（单文件上限 1 MiB）**，支持 MPSS 写入 `/readwrite/mcfg.tmp`、`/readwrite/mcfg_sw*`、`server_check.txt` 并完整读回（保持 UFS LUN 4/5 严格 `disk-writes=0`）。
2. **核实 MPSS 电源域保持**：核查 `IOQcomPIL.cpp` 中 MPSS `PAS 4` 启动后 `cx`/`mss` proxy 投票是否全程保持不释放，避免后续息屏/上线触发 `hotdog` 同款 modem watchdog。
3. **只读基带 / SIM / PDC QMI 探测**（`sweetbb >= 1`，纯逻辑解码头 + 宿主机 ASan/UBSan + 变异测试 `tools/tests/test-mh2lm-baseband-b0.py`）：
   - `DMS (2:1)`：`GET_DEVICE_SERIAL_NUMBERS (0x0025)`（IMEI/MEID）、`GET_OPERATING_MODE (0x002d)`（确认 `opmode=5`）、`GET_DEVICE_REV_ID (0x0023)`；
   - `UIM (11:1)`：`GET_SLOT_STATUS (0x0047)`、`GET_CARD_STATUS (0x002f)`（检查卡槽数、插卡在位状态、PIN/网络锁 `perso` 状态、USIM AID）；若已插卡，只读 `EF_ICCID (0x2fe2)` 与 `EF_IMSI (0x6f07)` 并按读序/去奇偶位解码验证 MCC/MNC（如 `46000` 中国移动）；
   - **`PDC (34:1)`**：带 SM8150 必需的 `TLV 0x11 = u32(0)` 查询 `GET_SELECTED_CONFIG (0x0022)` 与 `LIST_CONFIGS (0x0024)`，并顺带盘点 `modem_a:/image/modem_pr/mcfg/configs/mcfg_sw/` 下是否内置 CMCC / ROW_Commercial MBN，**彻底摸清后续切 `online` 是否会撞 `RFLM` 崩溃**；
   - `NAS (3:1)`：`GET_SERVING_SYSTEM (0x0024)` 确认零报错。

#### `B1`：`IOQcomBaseband` 控制面内核桥（纯逻辑可全测）
- **新增纯逻辑头文件**（`dxb/xnu/iokit/Kernel/arm/`）：
  - `IOQcomBasebandControl.h`：`AppleBaseband`（selector `0..45`、初始 `gManagerState=3`、`PowerOnModem(0/1)`、`SelfIdentify`、`TimeSync`、`BasebandState`）与 `AppleBasebandPCIControl` 状态机；
  - `IOQcomBasebandSahara.h`：Fake BHI `readRegister(4)`（返回未熔断默认 PK Hash）与 Fake Sahara `0x15` SBL1 镜像吞包状态机（等待 `boot_image_sent && modem_ready` 后发 `HELLO`）；
  - `IOQcomBasebandQmux.h`：6 字节 `QMUX ↔ QRTR` 转换、`QMI CTL (0x00)` 合成（`CTL_SYNC` 仅回响应）、QRTR 端口池化复用、严格 `(src_node, src_port)` 校验、NAS 上游多路复用（上限 3 路按 subscription 分组）；
  - `IOQcomBasebandData.h`：`BSP (0xe2)`（`0xb00c` 含 `TLV 0x15=1` + 嗅探 ICCID/IMSI、`0xb001`、`0xa000`/`0xa001`、`0xe00d`）、`RFS (0x2c)`（`0x0020` 回 `NO_EFFECT` + `TLV 0x11=0x1f`）、`PDC 0x27` / `UIM 0x6e` / `NAS & WDS 0x555b` / `WDS 0x28 profile 255` 本地应答、以及 `WDA`/`WDS`/`QOS` 端点 `{4, 1}` 改写与 `sweetbb=2` SIM-only WDS 门控；
  - `IOQcomBasebandPending.h`：8 s 在途 QMI 超时守卫、`DMS 0x002e` `4/5 → 1` 改写、软复位清理活跃 WDS 会话、WDS `0x0020` 3GPP/MobileIP 失败合成 `0x0022` 指示。
- **新增 IOKit 壳**：`IOQcomBaseband.{h,cpp}`：
  - 按严格顺序发布 `AppleIPAppender` + `AppleBasebandPCIMAVPDPManager` → `AppleBasebandPCIControl` → 18 个 `AppleBasebandPCIInterface`（重写 `matchPropertyTable()`、通道队列 `1024`、无持锁回调）→ 最后发布 `AppleBaseband`（`setName("baseband")`、复制 `/baseband` DT 属性、支持 `StartDevice`/`StopDevice`）。
- **宿主机测试**：`tools/tests/test-mh2lm-baseband-b1.py`（ASan/UBSan + 变异全杀）。

#### `B2`：原版 `CommCenter` 上线 + 退役 Stub + SIM/信号/中国移动驻网闭环
1. **ADT `/baseband` 节点**（`tools/mk-mh2lm-mdss-adt.py`）：在 `/baseband` 与 `/arm-io/baseband` 写入 `device_type="baseband"`, `compatible="baseband,n41"`, `class=3`, `config=<u32[10] {250, 500, 18500, 1000, 100, 100, 131, 37, 20, 100}>`（保持 `ADT_DISPCC` 字节不变，且核实 `/product unique-model` 含数字+`AP` 满足 `TelephonyUtilParseHardwareModel`）。
2. **`Mav17` 固件双路径部署**：从对应 `iPhone10,3` iOS 16.7.16 IPSW 解压 `Mav17*.bbfw` 的 `Info.plist` + `*.mbn` 到 `/usr/local/standalone/firmware/Baseband/Mav17/` 与 `/private/preboot/<BOOT_MANIFEST_HASH>/usr/local/standalone/firmware/Baseband/Mav17/`。
3. **`launchd` 正式切换**：恢复 `com.apple.CommCenter.plist`（含 `_LimitLoadToDeviceTree: baseband`），禁用 `CommCenter-noncellular`，给 `com.apple.voicemail.vmd` 加 `_LimitLoadToDeviceTree: baseband`，确认 `CommCenterMobileHelper` / `CommCenterRootHelper` / `callservicesd` / `identityservicesd` 完整，下线 `sweet-commcenter-stub`（保留 `sweetbb=0` 安全降级）。
4. **SM8150 PDC/MCFG 预检闭环**：依据 `B0` 实测结果，若本机 EFS 未激活匹配中国移动的 MCFG，在放行 `CommCenter` 切 `DMS online` 前通过内核 PDC 引导器按 `0x11`/`0x12` sub TLV 加载并激活对应 MBN，防止 `RFLM` 崩溃。
5. **实机验收**：已于 `0390` 在美版 AT&T `LM-G850UM` + 中国电信 `460-11` USIM 上完成闭环验收（详见 §5.3）。

### 5.3 `B2` 实机闭环实证与已知边界（`0390`，2026-12-17）

1. **实机验证通过的核心闭环（`0390`）**：
   - **LG `QMI_VSS_COMMON (svc=800)` `0x0602` 握手**：开机解锁 MPSS `simlock_task`，USIM 稳定进入 `READY (7)`；
   - **纯 4G LTE 自动驻网**：`dms-exit5` + `nas-data-centric`（`TLV 0x18=1 PS_ONLY` + `TLV 0x21=2 DATA_CENTRIC`, `TLV 0x17=0` 零写 UFS）+ 11 个美版 AT&T 硬件校准 LTE 频段守护（`att_home_rf_bands`: B2/3/4/5/7/12/14/29/30/46/66），自动注册中国电信 `460-11`（LTE Band 3, `reg=1 cs=2 ps=1 rif=8`, `tac=0x9c72`, RSRP `-86 ~ -88 dBm`, RSSI `-57 ~ -60 dBm`, SNR `+10 ~ +16 dB`），**120s 6/6 连续采样稳态通过**，0 `rflte_dm_rx` SSR、0 `ipa_dl_opt` SSR；
   - **原版 `CommCenter` 稳定与低功耗收口**：`IOQcomQRTR::closePort()` 补发 `DEL_CLIENT` 止漏、`IOQcomGLINK` 升至 32 通道、Apple `>=0x80` TLV 剥离与空 `NAS 0x0003` 本地应答（`3:3=17` 归零、`sigInd=151`）、`sweetbb=2` 下 `WDA 0x0020`/`WDS 0x00a2`/`QOS 0x002b` 本地 `SUCCESS` 与 `WDS 0x0020` `QMI_ERR_CALL_FAILED` + 3GPP `ESM #33` + `WDS 0x0022 DISCONNECTED` 彻底消除 `CommCenter` 247 Hz 空转（`wdsG` 由 `16,923 → 6`，空闲 30s `0 TX`）。息屏 3 分钟实测电池温度回落至 **`25.25 °C`**、PC 500 mA USB 保持 **`+321 ~ +370 mA` 净充电**、`PSCI-1` 空闲 **`98.4%`**、`PSCI-2` C4 **`89.8%`**；
   - **用户态 UI 实测**：控制中心显示**「中国电信」**，关闭 Wi-Fi 后状态栏显示 **`4G`**，设置 → **蜂窝网络** 完整呈现，原生 Auto-Lock 正常，`sweet-commcenter-stub` 正式退役。
2. **如实记录的 `B2` 阶段性已知边界**：
   - **状态栏 0 信号格（原版 `CommCenter` 策略，非信号弱/驱动故障）**：逆向本机 `iPhone10,3` iOS 16.7.16 `CommCenter` 二进制 `SignalStrengthController`，确证硬编码日志 `#I Data-only attached, reporting zero bars` 与 `#I Not CS attached, reporting one bar`。因中国电信 `460-11` 无 2G/3G CS 域（`cs=2`）且 `B2` 尚未接入 VoLTE/IMS，原版 `CommCenter` 主动将实测 4 格（`-86 ~ -88 dBm`）LTE 信号覆写为 0 格；待 `B4` 数据面与 `B6` VoLTE/IMS 注册后将自然恢复满格。
   - **关于本机无 IMEI（不伪造）**：LG TrustZone `imeiprot` 屏蔽 `DMS 0x0025` TLV `0x11`，核查本机 `ftm@0x0d000` 为 15 个 `'0'`（真实 IMEI 仅加密存于 EFS），严格遵循不伪造、不注入空/假 IMEI 原则。
   - **飞行模式开关后暂驻 `reg=2 LIMITED`（[BUG-018](BUGS.md#bug-018b2-开关飞行模式后基带驻留-reg2-limited四灰点)）**：冷启动 100% 自动 `reg=1 FULL SERVICE`，但手动开关飞行模式（`DMS LPM 1 → ONLINE 0`）后暂驻 `reg=2 LIMITED`（`n4d.39=2`，状态栏四灰点），重启恢复，已建档留待后续专项排查。
   - **Pre-IPA 下行断言窗口（将由 `B3` 根治）**：在 `B3` 加载 `IOQcomIPA` + `ipa_fws PAS 15` 前，若运营商 PGW 在默认承载下发大量未消费下行包，MPSS 存在偶发 `ipa_dl_opt_lte.c:550` 断言的窗口（`0389` 偶发 1 次，`0390` 0 次）；推进 `B3` 即可从根源消除。

#### `B3`：SM8150 IPA v4.1 底座（`0396` ✅ 实机闭环）
1. **ADT `/arm-io/ipa`**（`tools/mk-mh2lm-mdss-adt.py --ipa`）：`ipa-reg 0x01E40000/0x7000`、`ipa-shared 0x01E47000/0x4000`、`gsi 0x01E04000/0x28000`（全部按 `SOC_BASE` 偏移），`interrupt-parent=gic_phandle`，3-cell `interrupts` = INTID `343` (SPI 311, EDGE_RISING) / INTID `464` (SPI 432, LEVEL_HIGH)，LG 偏移 `ipa-fw 0x99900000/0x10000`、`ipa-gsi 0x99910000/0x5000`、`imem 0x146BD000/0x2000`、SMMU SID `0x520`/`0x522`（`ADT_DISPCC` 逐字节不变）。
2. **原生 `IOQcomIPA` + `SweetRPMh` + `IOQcomPIL` 协同**：
   - `IOQcomPIL` 在释放 MPSS (`PAS 4`) 前严格调用 `IOQcomIPA::prepareBeforeModemBoot(this)`，关机按 `cdsp → slpi → modem → venus → ipa_fws → adsp` 显式反序停机（已实测无看门狗重启 `fastboot`）；
   - 单写者 `SweetRPMh::requestBcmVoteByName()` 投满 11 路 SM8150 IPA BCM（`IP0` 按 `sm8150.dtsi:3645` SVS2 `125 KBps / unit(40) = voteY 3125` + `SH5/SH2/SN15/SN3/SN11/SN1/SN0/SH0/MC0/ACV`，`CN0` 仍经 `requestRegisterBandwidth()`），`apps_smmu` 独立 `mask=0` SMR 绑定 `0x520`/`0x522` 并 1:1 映射 LG IMEM `0x146BD000` 与 `SMEM 497 (8192 B)`；
   - `IOQcomIPA` 以 16 KiB 对齐单窗口映射 `0x01E40000/0x10000`（覆盖 reg+SRAM）与 `0x01E04000/0x28000`（GSI v2.0 `gsi_reg_v1.h`），鉴权启动 `ipa_fws (PAS 15)` → 初始化 IPA v4.1 寄存器与 23 段 `0x2800` SRAM/canary → 启动 4 条 AP GSI 通道 → 通过 GICv3 SPI 432 真中断完成 5 条空路由/过滤/头表立即命令 → 置 `SMP2P "ipa"=3` → 收到 uC `INIT_COMPLETED` 后经 `IOQcomQMP` 启用 `ipa_pc=1`；
   - 同步修复 `GenericInterruptController::straySPI()` 不再在中断禁用上下文直接 `IOLog`（改为 `thread_call` 异步输出），并将 `IOQcomIPA` 所有中断共享自旋锁统一为 `IOSimpleLockLockDisableInterrupt()`。
3. **`0396` 实机验收实证**：
   - `debug.sweet_ipa`: `m=1 hw=1 qmi=1 uc=1 pc=1 ver=0x8030300 sram=0x2800/0 gsi=0x1 ch=0xf imm=5 cb=5 flt=0/0 s2p=0/0x3 i20=3 i21=1 i22=1 i35=1 i23=3/57 dpm=1 wda=1 irq=1/17 rx=0 err=0/0`；
   - 双向 QMI `IPA (0x31:0x101 ↔ 0x31:0x201)`、`DPM (0x2F:0x20)`（`{4,1,cons=2,prod=11}`）与 `WDA (0x1A:0x20)`（Raw IP + QMAP v1）在冷启动与 2 次 MCFG SSR 期间 100% 自动重协商成功，**`0` SMMU fault、`0` 错误、`0` 杂散中断、`0` `ipa_dl_opt` 崩溃**；
   - `debug.sweet_bb_live`: 中国电信 `460-11` 4G LTE `reg=1 cs=2 ps=1 rif=8 tac=0x9c72`，Wi-Fi / 充电 / 无看门狗重启均零回退；`tools/tests/test-mh2lm-ipa-b3.py`（ASan/UBSan + `14/14` 变异全杀）及全套 10 组宿主机回归全绿。

#### `B4`：GSI v2.0 硬件环 + QMAP v1 + BSD `pdp_ip0..3` 4G LTE 蜂窝上网（`0398–0399` ✅ 实机闭环）
1. **GSI v2.0 活态 TX/RX 硬件环**（`IOQcomIPA.{h,cpp}` + `IOQcomIpaRegs.h` + `IOQcomIpaQmap.h`）：
   - `AP_MODEM_TX`（`ep 2 / ch 3 / ev 2 / rsrcGrp=0`，64 × 2 KiB 槽位，延迟收割 + D-cache clean + MSB-then-LSB 门铃）与 `AP_MODEM_RX`（`ep 11 / ch 6 / ev 3 / rsrcGrp=0`，32 × 16 KiB 页，8 KiB / 500 us 聚合 + `SW_EOF_ACTIVE` bit 21，GICv3 SPI 432 事件驱动 QMAP v1 聚合解复），`sweetipa` 默认值升至 `2`（无需修改 `unixnu.toml`）。
2. **原生 BSD `pdp_ip0..3` 与 WDS/WDA 双栈控制面联动**（`dxb/xnu/bsd/dev/sweet_pdp_net.{h,c}` + `IOQcomBasebandPdp.h` + `IOQcomBaseband.{h,cpp}`）：
   - 经 XNU 标准 BSD KPI **`net_init_add(sweet_pdp_net_do_init)`** 自动在 `dlil_init()`/`ether_family_init()` 后挂载 `pdp_ip0..3`（`IFNET_FAMILY_CELLULAR`、`IFT_CELLULAR`、`IFF_POINTOPOINT | IFF_MULTICAST`、`PF_INET` + `PF_INET6` plumber、`SIOCGIFMEDIA -> EOPNOTSUPP`），**对 `bsd_init.c` 零侵入**；
   - `IOQcomBaseband` 在 `IOQcomIPA::bootMode() >= 2` 时放开 `WDS`/`WDA`/`QOS` 门控，清理 `CommCenter` 出向 `WDA_SET_DATA_FORMAT`（`{3,4}->{4,1}`、Raw IP + QMAP v1、DL 最大聚合 `<= 16384 B`），独立追踪每个 `mux_id (1..4)` 的 IPv4/IPv6 上下文并驱动 `IFF_RUNNING`，接入 `AppleIPAppenderUserClient` selector `16`（block/unblock）及 SSR 全接口复位；
   - 同步在 `IOQcomPIL` 消除 `sweetbb >= 2` 下的 `post-mcfg` 探针 SSR #2 阻塞与开机冗余诊断探针，内核启动至 Wi-Fi 稳态耗时由 `~55–65 s` 降至 `~38 s`。
3. **`0398–0399` 实机验收实证**：
   - `SWEET PDP: planID=B4 phase=init attached=4/4 plumb=0/0`，`CommCenter` + `configd` 自动建立中国电信 `460-11` IPv4 + IPv6 双栈上下文（`fam=0->1->3`，真实地址 `10.199.52.155` + 默认路由），经历 MCFG SSR #2 自动断开并重建；
   - **纯 4G LTE 上网与 Safari 测速（关闭 Wi-Fi）**：Safari 网页浏览正常，下载均速实测 **`57.79 Mbps`**；`debug.sweet_ipa` 返回 **`tx=56451/0 rx=62215/0 irq=1/6381 flt=0/0 err=0/0`**，`debug.sweet_pdp` 返回 **`p0=3/0:56451/62215/215`**（整场 `118,666` 帧实测 **0 丢包、0 QMAP 坏帧、0 SMMU fault、0 硬件错误**），电池温度 `29.5 °C` / `+312 mA` 充电正常，Wi-Fi ↔ 4G 无感切换；
   - **`0399`（纯 `net_init_add()` 标准化版）** 再次实机验证 `p0=3/0:1480/2037/287`、`flt=0/0`、`err=0/0`；新增 `tools/tests/test-mh2lm-ipa-b4.py`（ASan/UBSan + `12/12` 变异全杀）及全套 11 组宿主机回归全绿。

#### `B5`：BlastDoor 沙盒 + 息屏功耗闭环 + 联合 SSR 自愈 + 驱动标准化清理（`0400–0401` ✅ 实机闭环）
1. **驱动标准化清理（零 `bsd_init.c` 网卡钩子 + 零轮询事件驱动）**：
   - 彻底移除 `bsd_init.c` 中遗留的 `sweet_wifi_ensure_ifnamer_control()` 与 `sweet_wifi_early_attach()`（`pdp_ip0..3` 与 `en0` 全部改由 IOKit 服务通过 XNU 标准 `net_init_add()` 自动挂载）；
   - `tools/mk-mh2lm-mdss-adt.py` 新增 `--wlan` 静态 `/arm-io/wlan` 节点（`ADT_DISPCC` 逐字节不变），`0400–0401` 实机命中 `dt-wlan-node result=0 exists=1`；
   - `SweetAppsDoor` 与 `SweetRPMh` 新增 `sweet_apps_door_wait` / `waitForExecutorReady` / `waitForSlot` / `waitForDisplayPower` / `waitForClockVote`，消除 `IOQcomPIL` / `IOQcomICNSS` / `IOQcomRPMhCC` 全部 RPMh `IOSleep` 轮询；`IOQcomClockProvider` 与 `IOQcomRPMhCC` 补齐标准 `registerService()`；`IOQcomPIL::logPostBootDiscovery()` 改由 `IOQcomQRTR::addServiceWatcher()` 事件驱动。
2. **BlastDoor 沙盒追踪与 SMS 基础设施**：
   - 新增纯逻辑头 `dxb/xnu/bsd/kern/sweet_sandbox_state.h` 并接入 `sweet_amfi.c`（默认 `sweetsbx=1`）：经 `mpo_proc_notify_exec_complete`（`seatbelt-profiles` entitlement）、`mpo_cred_label_associate_fork`、`mpo_proc_notify_exit` 与 `op 0/1/0x1e` 追踪沙盒进程，使 `sandbox_check(pid, NULL, 0)`（`op 2`）返回 `1`、支持 `op 0x1c`/`0x41`，并补齐 `op 5`（`sandbox_extension_issue` 合法 token 签发）与 `op 6`（`sandbox_extension_consume` 单调句柄）根治 `0400` 暴露的 `assetsd` `NSException`（`0401` 实测 `assetsd crashes: 0`）；
   - 在实机部署 `/private/var/mobile/Library/Preferences/com.apple.imdsmsrecordstore.plist`（`kIMDPersistenceLastBuild = 20H392`）。
   - **运营商实证边界（电信 `460-11`）**：实机日志确认中国电信 `460-11` 下行返回 `SWEET BB: planID=B2 phase=nas-rej rif=8 dom=1 cause=18`（`CS domain not available`, `cs=2 ps=1`），因电信已退 2G/3G CS 域，纯 4G LTE 下短信走 **SMS-over-IP（VoLTE / IMS）**，将在 `B6` 打通 IMS 注册后同步完成电信短信与通话实测（有 CS/SGs 域的运营商可直接走 `QMI WMS`）。
3. **4G 在线息屏功耗与联合 SSR 实机验收（`0400–0401`）**：
   - 连续三轮 4G LTE + Wi-Fi 双在线息屏窗口实测 `PSCI-2b` 真实 C4 掉电占比 **`97.9%–98.9%`**（远超 `> 92%` 目标，电池温度 **`21.0 °C`**，PC 500 mA USB 净充电 **`+358 ~ +368 mA`**）；
   - `IOQcomPIL::runModemSsrWork()` 严格协调 `IOQcomICNSS` + `IOQcomBaseband`（`sweet_pdp_net_reset_all`）+ `IOQcomModemServices` + `IOQcomIPA::notifyModemStopped(true)`，2 次 MCFG SSR 100% 自动恢复且 `LUN 5 disk-writes=0`（纯 RAM 只读即可稳定跨重启，无需写盘）；
   - `0401` 实机 `debug.sweet_ipa`: `flt=0/0 tx=233/0 rx=169/0 err=0/0`、`debug.sweet_pdp`: `p0=3/0:233/169/286`、`assetsd crashes: 0`；新增 `tools/tests/test-mh2lm-b5-sandbox-std.py`（ASan/UBSan + `12/12` 变异全杀）及全套 12 组宿主机回归全绿。

#### `B6`：VoLTE / IMS 注册、双向 SMS-over-IP 短信、通话信令与满格信号恢复（`0402–0406` ✅ 实机闭环）
1. **AP 侧 iOS 16 `CommCenter`（`Bambi` / `SipStack`）完整 QMI / IPv6 / IPsec 协议支撑**（`IOQcomBasebandIms.h` + `IOQcomBasebandQmux.h` + `IOQcomBaseband.{h,cpp}` + `sweet_pdp_net.{h,c}` + `corecrypto_rand.c`，默认在 `isFullDataEnabled()` 时启用 `sweetims=1`，保留 `sweetims=0` 开关，零 `unixnu.toml` 改动，零 `IOSleep()`）：
   - **IPv6 PDP 地址管理**（`dxb/xnu/bsd/dev/sweet_pdp_net.{h,c}`）：补齐 `SIOCSIFADDR_IN6` / `SIOCAIFADDR_IN6` / `SIOCDIFADDR_IN6` 与 `sweet_pdp_net_copy_v6_addrs()`，确保 `pdp_ip0` / `pdp_ip1` 获取运营商全球单播 IPv6 与 P-CSCF 地址；
   - **LTE VoPS 与 SMS-over-IMS 业务掩码**（`IOQcomBasebandIms.h`）：① 在 LTE 驻网时（`TLV 0x14/0x19`）将 `NAS 0x004D/0x004E` `TLV 0x21`（VoPS）原位翻为 `1`；② 在 `NAS 0x0074`（`IMS_PREF_IND` `TLV 0x01`, 9 B）与 `NAS 0x0073`（`TLV 0x10`, 9 B）中当基带已开启 VoLTE 语音位（`bit 0 = 1`）时原位补齐 SMS-over-IMS 位（`bit 1 = 1`，`0x1 → 0x3`），避免 `CommCenter` 仅注册 `voice` 而对下行 SIP `MESSAGE` 回 `488`；
   - **IMS APN 与 DAD / 媒体控制垫片**：① 出向 `WDS 0x0020`（APN `"ims"`）将 `TLV 0x19` 由 `IPv4v6 (3)` 改写为纯 `IPv6 (6)`；② 捕获 `WDS 0x002D`（`TLV 0x25/0x27/0x28` + `TLV 0x2E` P-CSCF 判别器），1 s 定时事件触发合成 `WDS 0x5561` DAD 完成指示（17 B 去重）；③ 经 5 ms `thread_call` 异步响应 `AUDIO (0xe1) 0x0033` VoIP ARI 呼叫事件（拒绝 `kEmergency=9`）与 `IMSRTP (0x28)` 会话控制（严格不对 `0x002A/0x002B` 链路监测发指示）；
   - **`DMS 0x0024` 空 MDN 归一化与 `DMS 0x0025` 缺 IMEI 开发板内存回退**：
     - **空 MDN 归一化（`ioQcomBbImsFixDmsVoiceNumber`）**：USIM+CSIM 卡在无 CDMA MDN 时基带返回 `DMS 0x0024` SUCCESS 空串或 `err=37`，原版 `CommCenter` 会丢弃且不标记 `QMICDMASettingsHandler` 就绪，导致 `DeviceInfo::isValid() == false` → `SimFiles[0]` 永久阻塞 `pdp_ip1`。将其归一化为规范的 7 字节 `TLV 0x02 = { FAILURE(1), QMI_ERR_NOT_PROVISIONED(0x0010) }`（已有真实非空号码时严格零改动透传）即可同时点亮 `SimFiles[1]` 与 `MSISDNPresent[1]`；
     - **缺 IMEI 开发板指南与临时回退解释（`ioQcomBbImsPatchDmsDeviceIds`）**：正常原厂 EFS/IMEI 完好的机器基带会在 `DMS 0x0025` 中返回真实 `TLV 0x11`，本函数检测到 `TLV 0x11` 存在时**严格不做任何修改（100% 原样透传）**；对于跨刷或 `ftm` 置零、基带省略 `TLV 0x11` 的开发板，若无 `TLV 0x11` 会导致 `CommCenter` 停留在 `DeviceID[0]` 无法拉起 IMS。本方案严禁硬编码或克隆其他设备 IMEI，仅在**纯内存响应包**中回退填入本机 `ftm` 自身的 15 位全零占位符 `"000000000000000"`（零 EFS/UFS 写入），实测已同时被 iOS `CommCenter`（`DeviceID[1]`）与中国电信 IMS 核心网（`SIP/2.0 200 OK`）接受；
   - **修复 SWEET 内核 IPsec PRNG（`dxb/xnu/libkern/crypto/corecrypto_rand.c`）**：因 SWEET 无 `corecrypto` kext（`g_crypto_funcs == NULL`），原 `cc_rand_generate()` 直接返回 `-1` 未写缓冲区，导致 `key_random()` 恒返 `0`、`key_do_getnewspi()` 为 `ipsec0` 与 `ipsec1` 分配相同 `SPI = 256` 触发 `NEIPSecDB` `UpdateSA failed`。在 `#if defined(ARM64_BOARD_CONFIG_SWEET)` 下回退至已由 `prng_random.c` 初始化的 HMAC-SHA256 DRBG `read_random()`，一并修复 IPsec SPI/IV、NECP 与 VM 压缩密钥随机源。
2. **`0405–0406` 实机验收全绿（中国电信 `460-11` 真网）**：
   - **`0405` VoLTE 语音信令闭环**：`RegMasks` 全部 16/16 位为 `1`（`0xffff`），`pdp_ip1` 激活，经 `ipsec0`/`ipsec1` 唯一随机 SPI 建立 3GPP IPsec-AKA ESP 隧道，`REGISTER` → `401 Unauthorized (AKAv1-MD5)` → SIM 算密钥 → 加密 `REGISTER` → **`SIP/2.0 200 OK`** + `SUBSCRIBE 200 OK` + `NOTIFY 200 OK`；实机拨出电话与接听来电全部打通（`INVITE`/`100`/`183`/`PRACK`/`UPDATE`/`180`/`200 OK`/`BYE`/`CANCEL`，`pdp_ip1` 实收 `846` 个远端 RTP 包），状态栏恢复 **3 格实心信号**，设置内本机号码与运营商正常显示；
   - **`0406` SMS-over-IMS 双向短信闭环**：`SWEET BB: planID=B6 phase=ims-pref-sms msg=0x0074 mode=8 0x1->0x3` → `CommCenter` 上报 `SMS over IMS is supported and set by baseband`、`Services Mask: voice,sms`，`REGISTER Contact` 携带 `+g.3gpp.icsi-ref="...mmtel"` 与 **`+g.3gpp.smsip`** → **`SIP/2.0 200 OK`** → **`active (sms,voice)`**（`kRegServicesMask: 5`）；实机发送短信与接收外部短信**双向 100% 正常**，且 `LUN 4/5 disk-writes=0`；
   - **宿主机验证**：新增 `tools/tests/test-mh2lm-b6-ims.py`（ASan/UBSan + **`23/23` 变异全杀**）与全套宿主机回归全绿；
   - **已知后续对接项**：通话语音媒体流（听筒/麦克风/早媒体语音提示播放）待后续 **[音频与震动总计划](AUDIO-HAPTICS-PLAN.md)**（双 `CS35L41` `SEC_MI2S` + `WCD934x` SLIMbus + ADSP CVD/`volte_rtp` 声道桥接）完成对接；开机后若极偶发撞上 carrier-bundle 刷新导致的 `SIM NotReady` 与 `Own Phone Numbers` 读卡竞态（导致 `SimFiles[0]`），重启一次即可恢复正常，后续可进一步消除。

---

## 6. 已知风险与缓解预案

| 风险点 | 具体表现 | 缓解与应对方案 |
|---|---|---|
| **1. 美版 AT&T 机器 (`LM-G850UM`) 的网络锁 / 频段 / MCFG** | 本机原厂为 AT&T 单卡 SKU（`m2_att_u.dig`）；插中国移动卡时需确认：① 是否无网络锁；② 是否已有匹配中国移动的 MCFG（否则切 `online` 撞 `RFLM` 崩溃）；③ LTE B39/B40/B41（TDD）与 B3/B8（FDD）频段支持情况 | **`B0` 插中国移动卡一次定性**：0 射频发射下读出 `UIM` `perso` 锁状态、ICCID/IMSI（`46000`）、`PDC` 激活配置与 `modem_a` 内置 MBN 清单；根据真值在 `B2` 决定是否先由内核加载 Commercial/CMCC MBN |
| **2. iOS 16.7.16 vs iOS 16.5 / iOS 27 的 `CommCenter` 细节差异** | `OneiOS` 主干验证在 iOS 27，`thyme`/`alioth` 验证在 iOS 16.5（均含 `iPhone10,3`） | 优先以同代 `iPhone10,3` iOS 16.5（`thyme`/`alioth`）的 ABI 为准，并在 `B1` 动手前快速抽查本机 16.7.16 `CommCenter` 的 `AppleBaseband` / `AppleIPAppender` / `BSP 0xe2` / `RFS 0x2c` 符号对齐 |
| **3. IPA v4.1 时钟/SMMU/顺序引发 SError 或 `INIT_DRIVER` 挂死** | `SMEM 497` / `ipa_fws` / SRAM canary / 资源组 / `SMP2P "ipa"` 任一步缺失都会导致 modem 侧 `INIT_DRIVER` 卡死 | 严格遵循 `hotdog` + `hakios.mpss.c` 验证过的初始化顺序，并在 `B3` 单独用 `sweetipa=1` 验证完底座与 QMI 握手后再进 `B4` 数据环 |
| **4. Wi-Fi 与基带共享 MPSS 的 SSR 耦合** | WCN3990 `wlan_pd` 托管在 MPSS 内，粗暴重启 MPSS 会断开 Wi-Fi 与远程 `sweet-deployd` | `B1–B4` 绝不无故重启 MPSS（Fake Sahara 吞包 + `DMS reset→LPM` 改写）；`B5` 再由 `IOQcomPIL` 统一编排联合 SSR |
| **5. 息屏待机耗电与 `BlastDoor` 沙盒回归** | 插卡待机若高频唤醒 APPS 会拉低 `PSCI-2b` C4；修改 `sweet_sandbox_syscall` 若误拦其他系统进程会引发权限故障 | `sweet_sandbox_syscall` 仅对 `sandbox_check(pid, NULL, 0)` 返回已登记状态，其他权限判定保持原语义零收紧；`B5` 强制 10–15 分钟长息屏验收 `C4 > 92%` |

---

## 7. 验收与文档同步规范

1. **宿主机门禁先于实机**：`B0`–`B5` 每阶段提交前在 Linux 宿主机跑通对应 `tools/tests/test-mh2lm-baseband-*.py`（ASan + UBSan + 变异全杀）与全仓回归测试。
2. **仅用 `fastboot boot` 验证**：本地构建 `bash tools/build-local-linux.sh`，严禁 `fastboot flash`。
3. **日志与文档闭环**：每阶段实机 0 真错闭环后，及时更新本计划以及 [STATUS.md](STATUS.md)、[BUGS.md](BUGS.md)、[README.md](../README.md) 与 [README.zh-CN.md](../README.zh-CN.md)。
