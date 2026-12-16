# MH2LM 原生基带与 SIM 卡（SM8150 MPSS X24 / `IOQcomBaseband` / 原版 iOS 16 `CommCenter` / IPA v4.1 + GSI v2.0）总计划

> **状态**：📋 **规划完成，待启动 `B0`（只读 QMI 侦察 + TFTP MCFG 核查）**
> **制定日期**：2026-12-16
> **前置基线**：`0343`（`6dd8b01a` / `00901dfe`）已 100% 实机 0 真错闭环异构底座（`U0–U4` UFS、`H0–H5` SCM/TCSR/SMEM/APCS/QMP/SMP2P/GLINK/QRTR/QMI、`P0/P1/P3/P4` ADSP+MPSS 冷启动与 PD-Mapper/RMTFS/TFTP 伴生服务）、Wi-Fi（`W0–W8`）、GPU（`G0–G6`）、显示/自动息屏（`D1–D4` + 原生 Auto-Lock）与充电/电池（`+1,991 mA` 快充 + `PSCI-2b` C4 深睡 92%–96%）。当前临时由 `tools/sweet-commcenter-stub/sweet-commcenter-stub.c`（52 KB）接管 `com.apple.commcenter.xpc` 以消除 `SpringBoard` 1.0 s 轮询并恢复自动息屏；本计划将其升级为 **100% 原生 iOS 16.7.16 `CommCenter` + 完整基带/SIM/4G LTE 数据/短信/通话信令闭环**。
> **硬件与软件参考**：LG G8X 原厂 `sm8150-mh2lm_common.dtsi` / `sm8150.dtsi` / `pinctrl-sm8150.c`、本机 `lgg8x_backup/{modem_a,fsg,modemst1,modemst2}.bin`、已验证的 `iPhone10,3` (`D22AP`) 原版 `/System/Library/Frameworks/CoreTelephony.framework/Support/CommCenter` 二进制逆向、Linux 主线 `drivers/net/ipa/`（IPA v4.1 / GSI v2.0）与 `ref/hackios-raphael`（SM8150 + iOS 16 `AppleBaseband` / `AppleBasebandPCI` / `QMUX↔QRTR` / IPA 架构参考）。

---

## 1. 架构总览与路线选型

### 1.1 为什么选择「原版 `CommCenter` + `AppleBasebandPCI` + `QMUX↔QRTR` 内核桥」

在 `0341` 中为了修复自动息屏，我们用 52 KB 的 `sweet-commcenter-stub` 承接了 `com.apple.commcenter.xpc`。若沿着「在用户态重写自研 `CommCenter`」路线做完整蜂窝功能，将不得不逆向并维护 **500+ 个未公开的 `com.apple.commcenter.*` XPC/Mach 消息协议**（涵盖 `SpringBoard`、`MobilePhone`、`MobileSMS`、`Preferences`、`TelephonyUtilities`、`configd`、`nehelper`、`CarrierBundle`、SIM Toolkit 等），工作量极大且极易因私有字段不匹配导致系统组件崩溃。

而对本机镜像中 **`iPhone10,3` (`D22AP`, Qualcomm MDM9655) 原版 iOS 16.7.16 `CommCenter`** 的实证分析表明：

1. **原版 `CommCenter` 原生说标准高通 QMI**：其直接链接 `/usr/lib/libQMIParserDynamic.dylib`，通过 IOKit 查找 **`AppleBaseband`**（电源/复位/基带状态机 UserClient）与 **`AppleBasebandPCI`**（`AppleBasebandPCIControl` + `AppleBasebandPCIInterface` 通道：`pbl`、`sahara`、`qmux1`、`qmux2`、`diag`、`at` 等）。
2. **`QMUX ↔ QRTR` 几乎 1:1 透传**：`qmux1` / `qmux2` 上的 QMUX 帧仅在标准 QMI SDU（7 字节头 + TLV 负载）前多了一个 **6 字节 QMUX 帧头**（`0x01, len16, flags, svc_type, client_id`），去掉这 6 字节后的 QMI 报文与 SM8150 `IOQcomQRTR` 上的高通 QMI **逐字节一致**！内核只需在 `IOQcomBaseband` 中合成 **`QMI CTL` (service 0)** 的 4 条基础控制命令（`GetVersionInfo`/`GetClientId`/`ReleaseClientId`/`Sync`），将 `(channel, svc, cid)` 映射到独立的 `IOQcomQRTR` 本地端口，并将苹果私有扩展服务（`0xe1..0xea`）干净回复 `QMI_ERR_NOT_SUPPORTED (94)`（或针对性响应），即可让原版 `CommCenter` 直接驱动 SM8150 集成 MPSS！
3. **一次性获得完整的原生 iOS 16 体验**：无需伪造 XPC，即可直接点亮原版 `CommCenter` + `AppleBasebandManager` (`ABM`)，顺带自然退役临时 `sweet-commcenter-stub`，原生支持 SIM 卡识别/PIN 解锁、状态栏信号格与运营商名称、设置→蜂窝网络、设置→关于本机（IMEI / ICCID / 调制解调器固件）、飞行模式、Carrier Bundle、SMS 短信、`pdp_ip0..3` 4G LTE 蜂窝数据、以及原生 Auto-Lock。

### 1.2 端到端系统架构

```text
+======================================================================================+
|  iOS 16.7.16 原版用户态 (退役 sweet-commcenter-stub，恢复原版 com.apple.CommCenter)  |
|  SpringBoard (信号格/运营商/Auto-Lock) | Settings (蜂窝/IMEI/ICCID) | Safari / SMS    |
|                        |                           |                       |         |
|                com.apple.commcenter.* XPC          |              BSD Socket / DNS   |
|                        v                           v                       v         |
|        原版 CommCenter + AppleBasebandManager (libQMIParserDynamic.dylib)  |         |
+========================|===========================|=======================|=========+
                         | IOKit UserClient          | IOKit Channels        | BSD ifnet
                         | (27 selectors)            | (pbl/sahara/qmux1/2)  | pdp_ip0..3
                         v                           v                       v
+======================================================================================+
|  XNU 内核 — 新增模块化原生驱动 (100% C++ 单写者，零轮询，全套宿主机 ASan/变异测试)   |
|                                                                                      |
|  +----------------------------------------+   +-----------------------------------+  |
|  | IOQcomBaseband (B1–B2 控制面桥)        |   | IOQcomIPA (B3–B4 硬件数据面)      |  |
|  |  • AppleBaseband (电源/状态/timesync)  |   |  • IPA v4.1 MMIO (0x01E00000)     |  |
|  |  • AppleBasebandPCIControl             |   |  • GSI v2.0 环 + SPI 432 真中断   |  |
|  |  • AppleBasebandPCIInterface           |   |  • QMAP v1/v4/v5 多路复用解封装   |  |
|  |    (pbl/sahara快路径/qmux1/qmux2/...)  |<=>|  • QMI IPA(49:1↔513) / DPM / WDA  |  |
|  |  • QMI CTL (0x00) 合成 + CID↔Port 表  |   |  • BSD pdp_ip0..3 (IFT_CELLULAR)  |  |
|  |  • WDS 生命周期监听 & 数据门控策略     |   +-----------------------------------+  |
|  +--------------------+-------------------+                    |                     |
|                       |                                        |                     |
|  ==================== | 已有 100% 实机闭环底座 (0256–0343) === | ==================  |
|  IOQcomQRTR (node=0) / IOQcomQMI / IOQcomGLINK (SPI 449) / IOQcomSMP2P (SPI 451)     |
|  IOQcomPIL (MPSS PAS 4 已在线 + ipa_fws PAS 15) / IOQcomModemServices (P3 RO EFS)    |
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

> 全部经 LG G8X 原厂内核 `sm8150-mh2lm_common.dtsi`、`sm8150.dtsi`、`pinctrl-sm8150.c`、本机 `lgg8x_backup` 分区及 `0256`/`0300` 实机启动日志（`sweetlog-0300-0.bin`）交叉核实。

| 项目 | LG G8X (`mh2lm`) 真值 | 现有底座状态 / 关键注意事项 |
|---|---|---|
| **基带形态** | **SM8150 集成 Hexagon MPSS (Snapdragon X24 LTE)**；外置 `pcie0` 已禁用（`sm8150-mh2lm_common.dtsi:51-53`），**无**外挂 PCIe 基带、**无** MBA ELF 加载 | 纯 QTEE `PAS 4` 冷启动，`0256` 起已默认 `sweetpil=3` 在线运行，固件版本 **`MPSS.HE.1.0.c4-00116-SM8150_GEN_PACK-1`** |
| **MPSS 保留内存** | `pil_modem_mem` = **`0x8E000000`**, **`0x0A000000` (160 MiB)**（相对标准 SM8150 **+18 MiB 偏移**） | 已在 `IOQcomPIL.cpp:41` 固化并实机验证；当前启动后处于 **`DMS opmode=5` (LPM 低功耗模式)**，零射频发射 |
| **IPA 固件保留内存** | `pil_ipa_fw_mem` = **`0x99900000`**, **`0x10000` (64 KiB)**，`PAS 15` (`"image/ipa_fws"`) | **⚠️ 与 `raphael` 关键差异**：标准 SM8150/`raphael` 为 `0x98700000`，LG G8X 偏移 +18 MiB！`IOQcomPIL.cpp:45` 已预设正确地址 `0x99900000`，`B3` 启用即可，**严禁照抄 `raphael` 地址** |
| **IPA GSI 固件保留内存** | `pil_ipa_gsi_mem` = **`0x99910000`**, **`0x5000` (20 KiB)** | **⚠️ 与 `raphael` 关键差异**：标准 SM8150 为 `0x98710000`，LG G8X 为 `0x99910000` |
| **IPA v4.1 + GSI v2.0 MMIO** | `ipa-base` = **`0x01E00000`** (`0x34000`), `gsi-base` = **`0x01E04000`** (`0x28000`)；`hw-ver = 15` (IPA v4.1)，EE = `0` | `B3` 加入 `/arm-io/ipa` ADT（遵循 `mk-mh2lm-mdss-adt.py` 规范，保持 `ADT_DISPCC` 字节不变） |
| **IPA / GSI 中断** | `ipa-irq` = **GIC SPI `311` (INTID `343`)**；`gsi-irq` = **GIC SPI `432` (INTID `464`)** | `B3`/`B4` 接入真 GICv3 硬中断（零轮询） |
| **IPA SMMU (`apps-smmu`)** | `ipa_smmu_ap`：**SID `0x520` / mask `0x0`**（IOVA `0x20000000..0x60000000` + IMEM `0x146BD000/0x2000` + `dma-coherent`）<br>`ipa_smmu_uc`：**SID `0x522` / mask `0x0`**（IOVA `0x40400000..0x60000000`） | 经现有单写者 `IOQcomSMMU` + `IOQcomIommuDomain`（`0x15000000`）分配，绝不绕过 `IOQcomSMMU` |
| **IPA 时钟与 RPMh BCM** | GCC：`gcc_ipa_clk` / `gcc_ipa_2x_clk` / `gcc_ipa_ahb_clk` / `gcc_ipa_sleep_clk` / `gcc_aggre_noc_ipa_clk` 等；RPMh BCM：`MC0`, `SH0`, `SH2`, `SH5`, `SN0`, `SN1`, `ACV`；AOP QMP 邮箱 | 时钟补齐至 `IOQcomGCC`；BCM 严格走单写者 `SweetRPMh` / `IOQcomRPMhBCM`；QMP 复用 `IOQcomQMP`（`0x0c300000`, SPI 389） |
| **异构 IPC 与 SMP2P** | APCS (`0x17C0000C`：GLINK bit 12 / SMP2P bit 14；无 IPCC)；MPSS GLINK SPI 449 (INTID 481)；MPSS SMP2P `<in=435, out=428>` SPI 451 (INTID 483)，**已含 `"ipa"` 出入项** | 全部已在 `H0–H5` 上线；`B3` 复用 `IOQcomSMP2P` `"ipa"` 项，绝不重复建边 |
| **已在线 MPSS QMI 服务** | `0300` 实机已发现 **46 个**活跃服务（`node=0`）：`WDS (1:1@61)`, `DMS (2:1@72)`, `NAS (3:1@57)`, `QOS (4:1@62)`, `WMS (5:1@67)`, `AUTH (7:1@64)`, `AT (8:1@65)`, `VOICE (9:2@56)`, `CAT (10:2@58)`, `UIM (11:1@59)`, `PBM (12:1@55)`, `LOC (16:2@76)`, `SAR (17:1@37)`, `WDA (24:1@23)`, `PDC (34:1@41)`, `DSD (42:1@71)`, `IMSS (47:1@60)`, **`IPA Q6 (49:513@31)`**, **`DPM (55:513@45)`** 等 | 开机即在线，无需额外加载 MPSS；`B0` 可立即通过 `IOQcomQMI` 对 `DMS`/`UIM`/`NAS` 做纯只读探测 |
| **SIM / UIM 硬件控制** | `pinctrl-sm8150.c:1748-1758`：**UIM1 (`gpio109..112`)**、**UIM2 (`gpio105..108`)**、`uim_batt` (`gpio113`) 及 PMIC UIM LDO **全部由 MPSS 固件直接托管**（注：`mh2lm` 存储 DTS 中的 `gpio48` 为 microSD 卡检测，**不是** SIM 检测） | **APPS 侧零 GPIO / 零 LDO 驱动需求！** 当前开发机为美版 AT&T SKU（`LM-G850UM`, `m2_att_u.dig` → 单 SIM 槽 1）；国际版 `LM-G850EMW` 为双 SIM，通过 `UIM_GET_CARD_STATUS (0x002f)` 动态获取槽位数，代码统一兼容单/双卡 |
| **固件与 EFS 存储** | `LUN 4 modem_a`（FAT 只读：`image/modem.*`, `image/ipa_fws.*`, `image/mcfg_sw/...`）；<br>`LUN 5`（`modemst1`/`modemst2`/`fsg`/`fsc`，6,272 KiB 内存只读镜像 + `assignMem(HLOS→HLOS\|MSS_MSA)`） | **绝对红线**：`LUN 4/5` 严禁直接回写物理盘（`disk-writes=0`，保护出厂校准/IMEI/`fsg` 不被破坏）；同时 `B0` 需排查 `IOQcomModemServices` 对 `readwrite/mcfg.tmp` 的 `TFTP unknown-opt` 告警 |

---

## 3. 现有底座盘点与增量缺口

| 层级 | 现有状态（`0343`） | 增量缺口 | 对应阶段 |
|---|---|---|---|
| **MPSS 引导与伴生服务** | ✅ `IOQcomPIL` (`PAS 4`) + `IOQcomModemServices` (PD-Mapper / RMTFS RO / TFTP) 全通 | 核查 `IOQcomModemServices.cpp:1661` TFTP 选项白名单（`timeout`/`do_unlink`/`truncate` 等导致 `readwrite/mcfg.tmp` 报 `unknown-opt`），确保 MCFG 配置正常下发 | `B0` |
| **QMI / QRTR 传输** | ✅ `IOQcomQRTR` + `IOQcomQMI` + 46 个 MPSS 服务在线 | 确认多本地客户端并发端口分配（`0x4100 + slot`）与异步 Indication 投递吞吐足够支撑 `CommCenter` 同时打开 ~20 个 QMI 客户端 | `B0` / `B1` |
| **iOS 基带控制面桥** | ❌ 当前仅有用户态临时 `sweet-commcenter-stub` | 新增原生 C++ `IOQcomBaseband`：`AppleBaseband`（27 selector）+ `AppleBasebandPCIControl` + `AppleBasebandPCIInterface`（`pbl`/`sahara`/`qmux1`/`qmux2`/辅助通道）+ `QMI CTL` 合成 + `QMUX↔QRTR` 零拷贝双向路由 + SIM-only WDS 门控 | `B1` |
| **原版 `CommCenter` 集成** | ⚠️ `launchd.plist` 运行临时 `sweet-commcenter-stub`；原版 `com.apple.CommCenter.plist` 含 `_LimitLoadToDeviceTree: baseband` | 补齐 `/baseband` ADT（或 `launchd.plist` 精确切换），上线原版 `CommCenter`、正式退役 `sweet-commcenter-stub`，保留 `sweetbb=0` 一键回退；验证 SIM / 驻网 / 信号 / IMEI / Auto-Lock | `B2` |
| **IPA v4.1 硬件平台** | ⚠️ `IOQcomPIL.cpp:45` 已预留 `ipa_fws (PAS 15, 0x99900000/64 KiB)` 但未在启动流程激活 | `/arm-io/ipa` ADT + `IOQcomPIL` 激活 `ipa_fws` + `IOQcomGCC` IPA 时钟 + `SweetRPMh` IPA BCM + `IOQcomSMMU` 绑定 `0x520`/`0x522`（含 IMEM）+ `SMP2P "ipa"` + QMI `IPA (49:1↔49:513)` / `DPM (55:513)` / `WDA (24:1)` | `B3` |
| **蜂窝高速数据面** | ❌ 尚无 GSI 驱动与 `pdp_ip*` 接口 | GSI v2.0 TX/RX 环（SPI 432 真中断）+ QMAP v1/v4/v5 解封装 + WDS 会话监听 + BSD `pdp_ip0..3`（`IFT_CELLULAR` / `IFEF_CELLULAR`）+ 放开 `B1` WDS 门控 | `B4` |
| **短信、功耗与自愈** | ⚠️ `PSCI-2b` 已稳定 92%–96%，尚未接入基带息屏低功耗过滤与 MPSS SSR | `WMS` 短信验收 + 息屏 QMI Indication 抑制（`NAS`/`DMS` 省电配置，保 C4 > 92%）+ `SMP2P`/`SERVREG_NOTIF` MPSS 崩溃自愈（联动 `IOQcomICNSS`）+ 评估 `userdata` 可选 EFS 叠加层 | `B5` |
| **通话信令与语音** | ❌ 尚无 ADSP 音频驱动 | 验证 `VOICE (9:2)` 呼入/呼出/振铃/挂断信令；实际通话音频通路挂钩后续 ADSP Slimbus / WCD9341 音频计划 | `B6` |

---

## 4. 核心架构原则与安全红线

1. **100% 原生 XNU C++ 单写者架构**：
   - 所有跨子系统交互必须经现有单写者驱动（`IOQcomQRTR` / `IOQcomQMI` / `IOQcomPIL` / `IOQcomSMP2P` / `IOQcomSMMU` / `IOQcomGCC` / `SweetRPMh` / `IOQcomQMP`），绝不旁路裸写 TCS、SMMU 或共享寄存器。
   - **纯逻辑与 IOKit 壳解耦**：参考 `IOQcomWcn3990*` 与 `IOQcomAdreno*` 的拆分范式，将协议状态机（`AppleBaseband` 控制机、`QMUX↔QRTR` + `CTL` 编解码、`Sahara` 快路径、`WDS` 策略与会话追踪、`QMAP` 编解码、GSI 环描述符计算）沉淀为可脱离内核独立编译的纯 C++ 头文件，确保每阶段均可运行**宿主机 ASan/UBSan + 变异全杀测试**。
2. **零 `IOSleep()` 轮询与事件驱动**：
   - 严禁在 IOKit 驱动或内核线程中使用定时 `IOSleep()` 轮询状态、收包或等中断；一切以 `IOQcomServiceReady.h` 异步回调、QRTR 收包回调、GICv3 真硬中断（SPI 311 / 432）与条件变量/事件源驱动。
   - 所有 `SWEET` 日志保持 `<= 254` 字节单行上限，热路径（收发包/QMUX 转发）严禁无门控打印。
3. **存储与出厂校准绝对安全（零写 LUN 0/4/5）**：
   - **严禁向 UFS LUN 5（`fsg` / `modemst1` / `modemst2` / `fsc`）或 LUN 4（`modem_a`）写入任何字节**（保持 `disk-writes=0`）。若 `B5` 阶段确需持久化部分非关键 EFS 项（如运营商偏好），只允许落盘在 `/private/var/` 下的独立只读/写叠加文件，永不触碰原厂 EFS/IMEI 分区。
4. **物理地址严格按 LG G8X 真值核对**：
   - 严禁直接复制 `hackios-raphael` 的物理地址或寄存器硬编码（尤其是 `pil_ipa_fw_mem = 0x99900000`、`pil_ipa_gsi_mem = 0x99910000` 与 `ADT_DISPCC` 字节不变约束）；一切从 LG G8X DTS 与 `mk-mh2lm-mdss-adt.py` 派生。
5. **分级启动开关与零回退门禁**：
   - 新增独立启动参数（注意保持 `unixnu.toml` boot-args 总长 `<= 607` 字节）：
     - `sweetbb=0`（完全关闭基带桥，一键回退）
     - `sweetbb=1`（`B0` 只读 QMI 侦察，不发射频/不发布 `AppleBaseband`）
     - `sweetbb=2`（`B1–B2` SIM + 控制面模式：发布 `AppleBaseband`/`AppleBasebandPCI` + WDS 数据门控保护）
     - `sweetbb=3`（`B4+` 完整蜂窝模式：控制面 + IPA/GSI `pdp_ip0..3` 数据面）
     - `sweetipa=0/1/2`（`0` 关闭 / `1` `B3` 底座+QMI 协商干跑 / `2` `B4` 完整 GSI + `pdp_ip` 数据面）
   - 严禁使用 `fastboot flash`，全程仅 `fastboot boot`；每次实机验收必须同时确认 **Wi-Fi (`en0`)、GPU (60 Hz)、显示/Auto-Lock、快充、以及 `PSCI-2b` C4 深睡（`>92%`）零回退**，且 `0 [ERROR]`。

---

## 5. 分阶段里程碑（`B0` → `B6`）

### 5.1 里程碑总览

| 阶段 | 核心目标 | 里程碑关键产出品 | 实机验收硬指标 | 状态 |
|---|---|---|---|---|
| **`B0`** | 只读 QMI 侦察 + TFTP MCFG 选项修复 | 内核只读探测 `DMS`/`UIM`/`NAS`；修复 `IOQcomModemServices` TFTP `unknown-opt` | 0 射频发射下读出真实 **IMEI/MEID**、**SIM 卡槽与在位状态**（插卡读出 ICCID/IMSI）、`opmode=5`；`tftp-err` 归零或仅剩预期不存在路径 | 📋 待开始 |
| **`B1`** | `IOQcomBaseband` 控制面内核桥（无用户态切换） | `AppleBaseband` + `AppleBasebandPCI` + `QMUX↔QRTR` + `CTL` + SIM-only WDS 策略 + 全套宿主机测试 | `sweetbb=2` 下内核零错发布全部 IOService 与通道；宿主机 ASan/UBSan + 变异 100% 全杀；零回退现有子系统 | ⬜ 待开始 |
| **`B2`** | 原版 iOS 16 `CommCenter` 上线 + 退役 Stub + SIM/信号闭环 | 恢复原版 `com.apple.CommCenter.plist`、下线 `sweet-commcenter-stub`、打通驻网与飞行模式 | 实机识别真实 SIM（支持热插拔/PIN）、退出 LPM 驻网、状态栏显示真实**运营商与信号格**、关于本机显示真实 **IMEI/ICCID/基带版本**、飞行模式正常、**Auto-Lock 零回退** | ⬜ 待开始 |
| **`B3`** | SM8150 IPA v4.1 底座（`ipa_fws` + 时钟/BCM/SMMU + QMI IPA/DPM） | `/arm-io/ipa` ADT、`PAS 15` 启动、IPA 时钟/BCM/SMMU、`SMP2P "ipa"`、双向 QMI `IPA (49)`/`DPM (55)`/`WDA (24)` | `sweetipa=1` 下 `ipa_fws` 鉴权启动成功、SMMU `0x520`/`0x522` 0 fault、IPA uC READY、双向 QMI `IPA`/`DPM`/`WDA` 握手 0 错完成 | ⬜ 待开始 |
| **`B4`** | GSI v2.0 硬件数据环 + QMAP + BSD `pdp_ip0..3` 4G LTE 上网 | GSI TX/RX 环（SPI 432 真中断）、QMAP 多路复用、WDS 会话监听、BSD `pdp_ip0..3` | 放开 WDS 门控，**关闭 Wi-Fi 后通过 4G LTE 正常打开 Safari 网页/解析 DNS（IPv4/IPv6）**、Wi-Fi ↔ 4G 自动切换无断流、持续收发 0 SMMU fault / 0 泄漏 | ⬜ 待开始 |
| **`B5`** | SMS 短信 + 息屏功耗闭环 + MPSS SSR 自愈 + EFS 策略 | `WMS` 短信验收、息屏 QMI Indication 省电过滤、`SMP2P`/`SERVREG` SSR 联动、可选 `userdata` EFS 评估 | 真实短信收发正常；插卡待机息屏 **`PSCI-2b` C4 > 92%**、底电流无异常抬升；MPSS 崩溃可干净恢复且不连带卡死 Wi-Fi | ⬜ 待开始 |
| **`B6`** | 语音通话信令验收（音频通路衔接后续 ADSP 计划） | `QMI VOICE (9:2)` 与 `MobilePhone`/`callservicesd` 联调 | 拨号呼出与来电振铃/接听/挂断信令全通（无声音问题记录并移交后续 ADSP Slimbus/WCD9341 音频计划） | ⬜ 待开始 |

---

### 5.2 各阶段详细工程设计

#### `B0`：只读 QMI 侦察 + TFTP MCFG 核查（风险最低、1 次实机即可定调）

- **目标**：在不启动射频、不替换 `CommCenter` 的前提下，验证 SM8150 MPSS 与 SIM 卡硬件链路（UIM1 供电、ATR、USIM 应用、IMEI、MCFG 载入）完全健康。
- **改动范围**：
  1. **TFTP 选项核查与修复**（`dxb/xnu/iokit/Kernel/arm/IOQcomModemServices.cpp`）：
     - 当前 `kOptNames[6]` 仅含 `blksize`/`wsize`/`timeoutms`/`tsize`/`rsize`/`seek`，遇到未识别选项即直接回 `ERR 8 (unknown-opt)` 并中止 `WRQ`。
     - 打印触发 `unknown-opt` 的具体选项名（如 RFC 2349 `timeout` 或高通扩展 `do_unlink`/`truncate`/`append`/`mkdir`），按 RFC 2347 规范正确处理已知高通扩展并忽略无需回执的非关键选项，确保 `readwrite/mcfg.tmp` 不再异常失败。
  2. **只读基带/SIM QMI 探测**（独立纯逻辑编解码器 + 在 `IOQcomPIL` MPSS 就绪后按 `sweetbb >= 1` 触发）：
     - `DMS (2:1)`：`GET_DEVICE_SERIAL_NUMBERS (0x0025)`（读取真实 IMEI / MEID）、`GET_OPERATING_MODE (0x002d)`（核实当前 `opmode=5` LPM）、`GET_DEVICE_REV_ID (0x0023)`。
     - `UIM (11:1)`：`GET_CARD_STATUS (0x002f)`（读取真实槽位数：AT&T 单卡 vs 国际版双卡、卡片在位状态 `PRESENT`/`ABSENT`、PIN 状态、USIM/CSIM 应用 AID）、若插卡则只读 `READ_TRANSPARENT (0x0020)` 读取 `EF_ICCID (0x2FE2)`。
     - `NAS (3:1)`：`GET_SERVING_SYSTEM (0x0024)` / `GET_RF_BAND_INFO (0x0031)`（确认当前未驻网且零报错）。
- **宿主机测试**：新增 `tools/tests/test-mh2lm-baseband-b0.py`（ASan/UBSan + 变异测试），覆盖 `DMS`/`UIM` TLV 正常帧、截断帧、单卡/双卡槽解析、ICCID BCD 反转与 TFTP 选项解析。
- **实机验收**：
  - 真实日志打印出非空有效 IMEI（脱敏/摘要校验）、`opmode=5`、`uim-slots` 与真实插卡状态（插卡时读出 ICCID）。
  - `tftp-err` 的 `unknown-opt` 告警清零；`disk-writes=0`、`0 [ERROR]`。

---

#### `B1`：`IOQcomBaseband` 控制面内核桥（`AppleBaseband` + `AppleBasebandPCI` + `QMUX↔QRTR` + SIM-Only WDS 策略）

- **目标**：构建完全独立于 `CommCenter` 上线的 XNU 原生控制面内核桥，在宿主机 100% 测透并在实机验证 IOService 注册零错。
- **模块拆分（严格遵循纯逻辑/IOKit 壳分离）**：
  - `dxb/xnu/iokit/Kernel/arm/IOQcomBasebandControl.h`（纯逻辑）：`AppleBaseband` 27 个 UserClient selector 状态机（`GET_RESET=0`, `GET_PMU_EXTON=1`, `POWER`, `RESET`, `SELF_IDENTIFY=15`, `TIMESYNC=20`, `GET/SET_MANAGER_STATE=22/23`, `GET/SET_BASEBAND_STATE=26/27` 等）及 `AppleBasebandPCIControl` 状态机。
  - `dxb/xnu/iokit/Kernel/arm/IOQcomBasebandSahara.h`（纯逻辑）：`pbl`/`sahara` 快路径状态机——因为 SM8150 MPSS 已由 `IOQcomPIL` 通过 `PAS 4` 启动完成，向 `ABM` 报告基带已处于运行态/按需吞掉空闲握手帧，绝不触发真实二次加载或重启 MPSS。
  - `dxb/xnu/iokit/Kernel/arm/IOQcomBasebandQmux.h`（纯逻辑）：
    - 6 字节 QMUX 帧头与标准 QMI SDU 双向转换；
    - 完整 `QMI CTL (service 0)` 合成：`SET_INSTANCE_ID (0x0020)`、`GET_VERSION_INFO (0x0021)`、`GET_CLIENT_ID (0x0022)`、`RELEASE_CLIENT_ID (0x0023)`、`SYNC (0x0027)`；
    - `(channel_id, qmi_svc, client_id) ↔ qrtr_local_port` 路由表与生命周期回收（通道关闭或 `CTL SYNC` 时自动释放所有对应 QRTR 端口，零端口泄漏）；
    - 苹果私有 QMI 服务（`0xe1..0xea`）统一安全应答 `QMI_ERR_NOT_SUPPORTED (94)`，防止 `CommCenter` 无限重试或超时崩溃；
    - **SIM-only 数据策略门控**（`sweetbb=2` 时启用，`B4` 切 `sweetbb=3` 后放开）：在 IPA/GSI 数据面就绪前，拦截 `WDS_START_NETWORK_INTERFACE (0x0020)` 并返回干净的 `CALL_FAILED`（同时允许 `WDS_GET_PROFILE_LIST` 等只读查询），避免 `CommCenter` 在无 `pdp_ip0` 时反复发起无效数据拨号导致状态机抖动。
  - `dxb/xnu/iokit/Kernel/arm/IOQcomBaseband.{h,cpp}`（IOKit 壳）：
    - 监听 `IOQcomPIL` MPSS 就绪（经 `IOQcomServiceReady.h`，零轮询）；
    - 注册 `AppleBaseband`（`AppleBasebandUserClient`）与 `AppleBasebandPCI`（`AppleBasebandPCIControl` + `AppleBasebandPCIInterface` 子节点，按 `ABPInterfaceProtocol` 暴露 `"pbl"`, `"sahara"`, `"qmux1"`, `"qmux2"`, `"diag"`, `"refs"`, `"at"`, `"vcom"`, `"gnss"`, `"boot_logger"` 等通道）；
    - 通道收发对接 `IOQcomQRTR` 异步回调，内部用有界无环队列 + 事件唤醒 UserClient 异步通知，杜绝持锁跨层回调死锁。
- **宿主机测试**：`tools/tests/test-mh2lm-baseband-b1.py`（ASan/UBSan + 变异全杀），覆盖全 27 个 selector、并发多 CID 申请/释放/`CTL SYNC` 回收、大包/截断/畸形 QMUX 帧、苹果 `0xe1..0xea` 拦截、SIM-only WDS 门控放行与阻断、并发通道断开零 UAF。
- **实机验收**：
  - `sweetbb=2` 启动后（暂不切换用户态 `CommCenter`），内核零错发布全部 `AppleBaseband` / `AppleBasebandPCIInterface` 服务，可用自检钩子在内核态跑通一次模拟 `CTL GetClientId(DMS/UIM) → QMI DMS/UIM 查询 → ReleaseClientId` 全链路；原有 Wi-Fi/GPU/Display/Auto-Lock/C4 零回退。

---

#### `B2`：原版 iOS 16 `CommCenter` 上线 + 退役 `sweet-commcenter-stub` + 真实 SIM/信号/驻网闭环

- **目标**：正式切回原版 iOS 16.7.16 `CommCenter`，退役临时 `sweet-commcenter-stub`，在真实手机上点亮 SIM 卡、运营商驻网、信号格、IMEI/ICCID 与飞行模式。
- **改动范围**：
  1. **设备树与 `launchd` 切换**：
     - 核查原版 `/System/Library/LaunchDaemons/com.apple.CommCenter.plist` 的 `_LimitLoadToDeviceTree: baseband` 与 `com.apple.CommCenter-noncellular.plist` 的 `_LimitLoadFromDeviceTree: baseband` 语义；
     - 在 `tools/mk-mh2lm-mdss-adt.py` 补齐所需 `/baseband` ADT 静态属性（保持 `ADT_DISPCC` 字节不变），并在根文件系统 `launchd.plist` 恢复原版 `CommCenter`、停用 `sweet-commcenter-stub`（保留 `sweetbb=0` 时可安全降级）。
  2. **`CommCenter` 实机联调与私有 QMI 补齐**：
     - 捕获首次启动原版 `CommCenter` 经 `qmux1`/`qmux2` 发出的完整 QMI 序列（重点观察 `DMS_SET_OPERATING_MODE (ONLINE=0)`、`UIM_GET_CARD_STATUS`、`UIM_REGISTER_EVENT`、`NAS_INITIATE_ATTACH`、`NAS_INDICATION_REGISTER`、`PDC` 配置、`0xe1..0xea` 请求）；
     - 针对 `CommCenter` 必查的任何 `AppleBaseband` / `AppleBasebandPCI` 属性或私有 QMI TLV 做精准、最小化补齐（绝不硬编码假运营商/假 IMEI，全部来自真实 MPSS）；
     - 核查 AT&T 美版 `LM-G850UM` 对国内 SIM 卡（中国移动/联通/电信）的射频频段、网络锁状态与 MCFG 自动切换行为（如涉及 `PDC` 选包，记录实测结果并在计划内精准处理）。
- **实机验收**：
  - `sweet-commcenter-stub` 不再运行，原版 `CommCenter` 常驻且 CPU 闲置 `< 1%`、0 崩溃、0 重启循环；
  - 插入真实 SIM 卡后：**状态栏显示真实运营商名称与信号格**；热拔插 SIM 卡弹出原生「未安装 SIM 卡」/自动重新识别；设置 PIN 锁时弹出原生解锁界面；
  - 「设置 → 通用 → 关于本机」显示真实 **IMEI**、**ICCID**、**运营商** 与 **调制解调器固件版本**；
  - 控制中心/设置切换**飞行模式**可真实驱动 `DMS_SET_OPERATING_MODE` 在 `LPM (1)` 与 `ONLINE (0)` 间无错切换；
  - 原生 **40s 暗屏 → 60s 自动息屏**（Auto-Lock）与 Wi-Fi/GPU 100% 零回退。

---

#### `B3`：SM8150 IPA v4.1 底座（`ipa_fws` `PAS 15` + 时钟/BCM/SMMU + QMI `IPA`/`DPM`/`WDA`）

- **目标**：在不开数据收发前，先把 SM8150 IPA v4.1 硬件引擎、固件、电源/时钟/带宽投票、SMMU 映射和 MPSS 端 QMI 控制握手全部打通并单独验收。
- **改动范围**：
  1. **ADT 扩展**（`tools/mk-mh2lm-mdss-adt.py`）：新增 `/arm-io/ipa` 节点，携带 LG G8X 精确真值：
     - `reg`：`0x01E00000 / 0x34000`（IPA）、`0x01E04000 / 0x28000`（GSI）；
     - `interrupts`：SPI `311`（INTID `343`）、SPI `432`（INTID `464`）；
     - LG 偏移保留内存属性：`ipa-fw = 0x99900000 / 0x10000`、`ipa-gsi = 0x99910000 / 0x5000`、`ipa-imem = 0x146BD000 / 0x2000`；
     - SMMU SID：`0x520`（AP）、`0x522`（uC）。
  2. **`IOQcomPIL` 启用 `ipa_fws` (`PAS 15`)**：`IOQcomPIL.cpp:45` 已配置 `0x99900000 / 64 KiB`，在 `sweetipa >= 1` 时加载并鉴权 `modem_a:/image/ipa_fws.mdt/.b*` 与 GSI 固件。
  3. **时钟与带宽单写者扩展**：
     - `IOQcomGCC` 补齐 IPA 核心时钟与 `GCC_IPA_BCR` 复位脉冲；
     - `SweetRPMh` / `IOQcomRPMhBCM` 接入 IPA 所需 BCM 投票（`MC0`/`SH0`/`SH2`/`SH5`/`SN0`/`SN1`/`ACV`），严格复用既有聚合仲裁，绝不冲突显示/GPU 投票。
  4. **SMMU 映射**：通过 `IOQcomSMMU` + `IOQcomIommuDomain` 绑定 `ipa_smmu_ap (0x520)`（含 IMEM `0x146BD000/0x2000` 恒等/指定映射）与 `ipa_smmu_uc (0x522)`。
  5. **`IOQcomIPA` 底座与 QMI 握手**（`dxb/xnu/iokit/Kernel/arm/IOQcomIPA.{h,cpp}` + 纯逻辑头 `IOQcomIpaProtocol.h`）：
     - IPA v4.1 硬件复位、SRAM/共享内存布局初始化、`SMP2P "ipa"` 握手、uC 初始化（等待 uC READY 中断 SPI 311，零轮询）；
     - 在 `IOQcomQRTR` 上发布 APPS 侧 QMI 服务 **`IPA (49:1)`** 并连接 MPSS **`IPA Q6 (49:513@0:31)`**，完成 `INDICATION_REGISTER` → `INIT_MODEM_DRIVER` → `INIT_MODEM_DRIVER_CMPLT` 双向握手；
     - 连接 MPSS **`DPM (55:513@0:45)`** 执行 `OPEN_PORT` 注册嵌入式 RMNET 数据端点（EP），配合 **`WDA (24:1@0:23)`** 协商 QMAP 聚合格式（DL/UL aggregation & mux ID）。
- **宿主机测试**：`tools/tests/test-mh2lm-ipa-b3.py`（ASan/UBSan + 变异全杀），覆盖 QMI `IPA`/`DPM`/`WDA` TLV 编解码、IPA v4.1 SRAM/滤波器偏移计算与 LG G8X 地址约束断言。
- **实机验收**：
  - `sweetipa=1` 下 `ipa_fws` `PAS 15` 鉴权通过；IPA uC READY 中断触发；SMMU `0x520`/`0x522` `CB_FSR` 0 fault；双向 QMI `IPA` + `DPM` + `WDA` 协商 0 错闭环；原有子系统 0 回退。

---

#### `B4`：GSI v2.0 硬件环 + QMAP + BSD `pdp_ip0..3` 4G LTE 蜂窝数据面

- **目标**：打通真正的 4G LTE 高速蜂窝数据收发，接入原版 `CommCenter` 驱动的 BSD `pdp_ip0..3` 网卡，实现关 Wi-Fi 纯 4G 上网。
- **改动范围**：
  1. **GSI v2.0 DMA 通道与真硬中断**（`IOQcomIpaGsi.{h,cpp}`）：
     - 配置 APPS ↔ IPA TX/RX GSI 通道（EE=0，Channel Ring + Event Ring，全部经 `ipa_smmu_ap` Stage-1 IOVA 池分配，零 `<4 GiB` 物理限制、零内存泄漏）；
     - 接入 GICv3 SPI `432`（INTID `464`）真硬中断（ISR 内快清/屏蔽 → 专用 `thread_call` 收割 Event Ring → 重开中断，零轮询）。
  2. **QMAP 帧封装/解封装**（纯逻辑 `IOQcomIpaQmap.h`）：
     - 实现 QMAP v1/v4/v5 头部解析、DL 聚合包拆分、padding 剥离、`mux_id` 到 `pdp_ipN` 路由，以及 TX 侧 QMAP 头封装与零拷贝 mbuf 发送。
  3. **WDS 会话监听与 BSD `pdp_ip0..3`**（`dxb/xnu/bsd/dev/sweet_pdp_net.c` + `IOQcomBaseband` WDS 钩子）：
     - 在 `sweetbb=3` + `sweetipa=2` 时放开 `B1` 的 WDS 数据门控；
     - 监听 `CommCenter` 经 `qmux1`/`qmux2` 发出的 `WDS_BIND_MUX_DATA_PORT (0x00a2)`、`WDS_START_NETWORK_INTERFACE (0x0020)`、`WDS_STOP_NETWORK_INTERFACE (0x0021)` 与 `WDS_GET_CURRENT_SETTINGS (0x002d)`，自动维护 `mux_id ↔ pdp_ip0..3` 绑定、MTU、链路 Up/Down 事件；
     - 注册原生 BSD 蜂窝接口 `pdp_ip0`..`pdp_ip3`（`IFT_CELLULAR` / `IFEF_CELLULAR` / `IFNET_FAMILY_CELLULAR`，Raw IPv4/IPv6 无以太网头），对接 `configd` / `nehelper` / `mDNSResponder` 路由与 DNS 自动下发。
- **宿主机测试**：`tools/tests/test-mh2lm-ipa-b4.py`（ASan/UBSan + 变异全杀），覆盖 GSI 环回绕、QMAP 单包/多包聚合/非法长度/异常 `mux_id` 边界、IPv4/IPv6 Raw IP 识别与 WDS 多路 PDP 生命周期状态机。
- **实机验收**：
  - 关闭 Wi-Fi，在「设置 → 蜂窝网络」开启蜂窝数据，状态栏出现 **`LTE` / `4G`** 标识；
  - 原生 **Safari** 经 `pdp_ip0` 正常解析 DNS 并加载网页（含 HTTPS 与大文件下载），IPv4 / IPv6 均无丢包异常；
  - 反复开关 Wi-Fi 验证 **Wi-Fi (`en0`) ↔ 4G LTE (`pdp_ip0`) 自动无缝切换**；
  - 连续收发 10,000+ 帧后校验：**0 SMMU fault、0 DMA 泄漏、0 `tx_drop`/`rx_drop` 异常、0 内核报错**。

---

#### `B5`：SMS 短信 + 息屏低功耗闭环 + MPSS SSR 自愈 + EFS 持久化评估

- **目标**：把基带从「能用」提升到「可日常插卡待机」，守住我们此前打下来的低功耗和稳定性基线。
- **改动范围**：
  1. **SMS 短信闭环**：实机验证 `CommCenter` 经 `QMI WMS (5:1)` 与原生「信息」App 收发真实短信（含中文 UCS-2、长短信分段与推送通知）。
  2. **息屏低功耗与唤醒控制**：
     - 联动 `SweetFBService.inc` / `IOPMrootDomain` 息屏事件，检查并治理息屏期间 `NAS` 信号强度变化（`SIG_INFO_IND`）、小区重选等 QMI Indication 频繁唤醒 APPS 的问题（协助 `CommCenter` 正确进入低功耗报告掩码 / 必要时挂起 IPA 非活跃时钟与 BCM 投票）；
     - 实机长息屏测量 **`PSCI-2b` C4 深睡驻留率** 与电池电流曲线，确保插卡待机仍维持 **`> 92%` C4** 且不出现 `0341` 前的待机高耗电回退。
  3. **MPSS SSR（子系统崩溃自愈）**：
     - 接入 `IOQcomSMP2P` MPSS `"slave-kernel"` fatal 边沿与 `SERVREG_NOTIF` 状态，协调 **`IOQcomBaseband` + `IOQcomIPA` + `IOQcomICNSS`（WCN3990 共用 MPSS！）** 的有序停机、资源回收、重启与 `AppleBaseband` 复位上报，避免基带异常时拖垮内核或导致 Wi-Fi 死锁。
  4. **EFS 持久化评估**：
     - 统计实机多轮开关机/插拔卡期间 RMTFS 发起的写请求；若全流程在只读 RAM 快照下无功能缺失则维持零写盘；若确有跨重启必须保留的运营商配置项，则设计严格隔离在 `/private/var/sweet-efs/` 的校验叠加层（**永不直接写入 LUN 5 `fsg`**）。
- **实机验收**：
  - 真实短信收发 100% 成功；
  - 插卡 4G 待机 10–15 分钟息屏日志：`PSCI-2b` C4 **> 92%**、IPA/GSI/QMUX 无异常唤醒风暴、`0 [ERROR]`；
  - 飞行模式反复切换 10 轮 + 重启 3 轮无内存/端口泄漏。

---

#### `B6`：语音通话信令验收（与后续 ADSP 音频子系统衔接）

- **目标**：验证纯控制面的语音通话能力，明确与后续音频计划的接口边界。
- **改动范围**：
  - 实机测试通过原生「电话」App 拨号及接收来电，验证 `QMI VOICE (9:2)`（`DIAL_CALL` / `ANSWER_CALL` / `END_CALL` / `ALL_CALL_STATUS_IND`）及 VoLTE（若运营商与 `IMSS 47:1` 允许）或 CSFB（若当地仍有 3G/2G 回落）信令状态流转。
  - **明确边界**：因当前 `mh2lm` 尚未实现 ADSP Slimbus / WCD9341 音频驱动，本阶段验收以「呼出接通计时、来电振铃界面、正常挂断、不崩溃 `callservicesd`/`CommCenter`」为准；真实通话声音通路将直接作为后续 **ADSP 音频子系统计划** 的上层消费者接入。

---

## 6. 已知风险与缓解预案

| 风险点 | 具体表现 | 缓解与应对方案 |
|---|---|---|
| **1. 美版 AT&T 机器 (`LM-G850UM`) 的网络锁 / MCFG 限制** | 本机分区含 `m2_att_u.dig`（AT&T 单卡 SKU）；插入国内运营商 SIM 卡时可能遇到运营商锁、缺少对应 MCFG 导致无法驻网或仅能 LTE-only（国内已退 3G，无 VoLTE 无法语音） | **`B0` 第一时间实测定性**：只读查询 `UIM_GET_CARD_STATUS`（检查 perso/network lock 位）与 `PDC_LIST_CONFIGS`；若为无锁机且仅缺国内 MCFG，可在 `B2` 确认 `PDC` 通用配置（ROW/Commercial）；即使无 CSFB 语音，4G LTE 数据与短信仍可完整闭环 |
| **2. `CommCenter` 对苹果私有 QMI 服务（`0xe1..0xea`）或特定 `AppleBaseband` 属性强依赖** | iOS 16 `CommCenter` 可能在启动初期查询某些 `iPhone10,3` MDM9655 专有 TLV 或 IORegistry 属性，缺失时卡在「正在搜索…」或重启 | `B1` 内置细粒度限频 QMUX 抓包诊断（按 `sweetbb` 调试位开启），`B2` 首次上机即可精确看到每条未满足的 QMI 请求或 UserClient selector，逐条按真实规范补齐 |
| **3. `CommCenter` `launchd` 启动条件与自动息屏回归** | 原版 `com.apple.CommCenter.plist` 依赖 `_LimitLoadToDeviceTree: baseband`；若启动失败导致 `com.apple.commcenter.xpc` 缺位，`SpringBoard` 会回退到 1.0 s 轮询破坏 Auto-Lock | `B2` 切换时先经 `sweet-ctl.py` 远程核查 `CommCenter` PID 与 `SpringBoard` 唤醒频率；任何异常均可通过 `sweetbb=0` 一键回退，绝不阻塞日常可用性 |
| **4. IPA v4.1 时钟/SMMU/BCM 顺序不当引发 SError 或 SMMU Fault** | IPA 寄存器未开时钟即访问会触发同步外部中止（SError）；IMEM `0x146BD000` 或 SMMU `0x520` 映射缺失会触发 SMMU Fault | 严格拆分 **`B3`（纯底座+QMI 干跑，`sweetipa=1`）** 与 **`B4`（GSI 收发，`sweetipa=2`）**，所有 MMIO 访问前强制门控 `IOQcomGCC` 时钟就绪、`SweetRPMh` BCM ACK 与 `IOQcomSMMU` 上下文绑定成功 |
| **5. Wi-Fi 与基带共享同一 MPSS 导致的 SSR 耦合** | SM8150 上 WCN3990 的 `wlan_pd` 托管在 MPSS 用户 PD 内，粗暴复位 MPSS 会同时打断正在运行的 Wi-Fi 与远程 `sweet-deployd` 连接 | 绝不在 `B1`–`B4` 中触发无故 MPSS 重启（`Sahara` 走已启动快路径）；`B5` 的 SSR 逻辑统一由 `IOQcomPIL` 协调先停 `IOQcomICNSS` + `IOQcomIPA` + `IOQcomBaseband` 再有序恢复 |
| **6. 息屏蜂窝待机耗电反弹** | 4G 驻网后若基带高频推送 `NAS`/`QMUX` Indication 或 IPA 时钟/BCM 常驻投票，会打断 `PSCI-2b` C4 深睡 | 将功耗验收设为 **`B5` 硬门禁**：实机 10–15 分钟长息屏必须达到 `PSCI-2b` C4 `> 92%` 且电池电流与飞行模式基线偏差可控 |

---

## 7. 验收与文档同步规范

1. **宿主机门禁先于实机**：`B0`–`B5` 每个阶段提交前必须在 Linux 宿主机跑通对应 `tools/tests/test-mh2lm-baseband-*.py`（ASan + UBSan + 变异全杀）与全仓现有回归测试。
2. **仅用 `fastboot boot` 验证**：本地构建 `bash tools/build-local-linux.sh`，经 `fastboot boot` 单次实机测试，严禁 `fastboot flash`。
3. **日志与文档闭环**：每阶段实机 0 真错闭环后，及时更新本计划的状态表以及 [STATUS.md](STATUS.md)、[BUGS.md](BUGS.md)、[README.md](../README.md) 与 [README.zh-CN.md](../README.zh-CN.md)。
