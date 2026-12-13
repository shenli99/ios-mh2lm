# MH2LM 原生 Wi-Fi（WCN3990 SNOC / ICNSS / QMI WLFW / `ath10k` / iOS 16 `en0` + `wifid`）总计划

> **状态**：🚀 **活跃推进中（`W0`–`W3b` `0276` 已 100% 实机闭环并首次原生扫出 7 个真实 Wi-Fi 热点，现进入 `W4` 802.11 STA / HTT 数据面 / `en0`！）**
> **制定日期**：2026-12-13
> **前置基线**：`0263`（`ceab571`，[sweetlog-0263-0.bin](../../logs/sweetlog-0263-0.bin)）已 100% 实机 0 真错闭环 Track U（`U0–U4`）、Track H（`H0–H5` + 统一 `IOQcomServiceReady.h` + SCM 不中止 `QCOM_SCM_INTERRUPTED` 会话）、Track P（`P0/P1/P3/P4`）、**`W0` / `W1` / `W2`**（纯只读 ext4 读取 LUN 0 `vendor_a:/etc/wifi/GLOBAL/bdwlan.bin` 26,328 B → `HOST_CAP 0x34` / `DYN_FEAT 0x3b` / 5 段分块 `BDF_DOWNLOAD 0x25` / `CAL_REPORT 0x26` → 实机收到 **`WLFW_PIN_CONNECT_RESULT_IND 0x2c`** 与 **`WLFW_FW_READY_IND 0x21`** → `MAC_ADDR 0x33` `98:b8:ba:13:5d:44` → `w2-ready`）。
> **硬件与软件参考**：LG G8X 原厂 `sm8150.dtsi` + 本机 `lgg8x_backup/{vendor_a,modem_a,ftm}.bin` 真值、Linux 7.0 `ath10k` (SNOC)、`ref/hackios-raphael`（SM8150 + iOS 16.5 `IO80211`/`wifid`/`configd` 实证路线）。

---

## 1. LG G8X（`mh2lm`）WCN3990 SNOC 硬件真值表

> 全部经 `android_kernel_lge_sm8150/arch/arm64/boot/dts/qcom/sm8150.dtsi:3828-3862`、`sm8150-regulator.dtsi`、`COM7_PartitionsList.xml` 与本机 `lgg8x_backup/{modem_a,vendor_a}.bin` 交叉核实。

| 项目 | LG G8X (`mh2lm`) 真值 | 现有底座状态 / 注意事项 |
|---|---|---|
| **SNOC MMIO** | `0x18800000`, `0x800000` (8 MiB) | `W0` 加入 `/arm-io/icnss` ADT |
| **12 路 CE 中断** | GIC SPI `414..425` → **INTID `446..457`**（level-high, flags=`4`） | `W0` 加入 `/arm-io/icnss` ADT，`W3` 接入真硬中断（零轮询） |
| **SMMU (`apps_smmu`)** | `0x15000000`，**SID `0x0640` / mask `0x1`**（`SMR = 0x80010640`） | **`IOQcomSMMU` + `IOQcomIommuDomain` 已原生支持！** `0256` 实锤该 SID 100% 空闲 |
| **SMMU IOVA 窗口** | `0xa0000000`, `0x10000000` (256 MiB) + MSA 恒等映射 | 全部 DMA 经 Stage-1 39-bit IOVA，兼容 `4.75 GiB` RAM 无需 `<4 GiB` 物理约束 |
| **MSA 保留内存** | `pil_wlan_fw_mem` = **`0x8BC00000`, `0x180000` (1.5 MiB)** | LG G8X **未偏移**；`IOQcomSCM` 已内置 `HLOS(3)`/`MSS_MSA(15)`/`WLAN(24)`/`WLAN_CE(25)` |
| **4 路 PMIC VRM 电源轨** | **`ldoa1`** (`752 mV`), **`ldoa7`** (`1800 mV`), **`ldoc2`** (`1304 mV`), **`ldoc11`** (`3104–3312 mV`) | **与 `raphael` 关键差异**：LG G8X `sm8150.dtsi` **无 `ldoc10`**！严格经单写者 `SweetRPMh` 扩展，预留 BT 共享仲裁 |
| **时钟** | 无 DT `clocks`；上电期经 `IOQcomQMP` 启停 `{class: clock, res: qdss, val: 1/0}` | 复用现有 `IOQcomQMP`（`0x0c300000`, SPI 389） |
| **SMP2P 崩溃监听** | MPSS edge (`kIOQcomSmp2pEdgeMpss=0`), entry `"wlan"` bit 0/1 | 复用现有 `IOQcomSMP2P`（`435/428`, SPI 451） |
| **固件与 BDF 真源** | `LUN 4 modem_a`: `image/wlanmdsp.mbn` (`4,057,088 B`) + `image/bdwlan.bin` (`26,328 B`, 通用回退)<br>`LUN 0 vendor_a` (ext4 4K): `/etc/wifi/GLOBAL/bdwlan.bin` (`26,328 B`, `sha256=79f9e452…`, == `CN/bdwlan.bin`, LG G8X 原厂调优 BDF！) | 零外部 RAM 盘依赖！`W2` 实现轻量只读 ext4 读取 `vendor_a`（`modem_a` 自动回退），并支持覆盖测试 |
| **WLAN MAC 来源** | **LG G8X 实锤**：`DMS 0x005c` 返回 `qmi-err=16` (`NOT_PROVISIONED`)；反汇编原厂 `vendor_a/bin/wififtmd` 并核实 `ftm.bin` 确认原厂 WLAN MAC（`LGFTM_WLAN_MAC_ADDR`）位于 **UFS LUN 0 `ftm` 分区偏移 `0x6000`（6 字节，`98:b8:ba:13:5d:44`）** | `W1` 只读 `ftm@0x6000`（`DMS` 作回退），零写入 LUN 0 |

---

## 2. 核心架构原则与安全红线

1. **底层平台 100% 原生单写者**：电源轨走 `SweetRPMh`（绝不旁路裸写 TCS）、SMMU 走 `IOQcomSMMU`/`IOQcomIommuDomain`、TZ 权限走 `IOQcomSCM`、QMI/QRTR 走 `IOQcomQRTR`/`IOQcomQMI`、时钟走 `IOQcomQMP`、崩溃通知走 `IOQcomSMP2P`、12 路 CE 走真 GICv3 硬中断（零轮询）。
2. **协议栈务实分层（全自包含原生 XNU C++）**：不再在构建期外挂 600 MB Linux 7.0 + FreeBSD LinuxKPI 外部源码包，而是直接在 `dxb/xnu` 内实现 100% 自包含、可宿主机 ASan/UBSan + 变异全测的原生 XNU C++ WCN3990 SNOC 驱动（`IOQcomWcn3990.{h,cpp}`：CE64 + DDR RRI + GICv3 level-high 中断 + HTC 2-credit 流控 + WMI-TLV + HTT），`W4` 直接复用仓内已有 `sweet_bearssl` 实现 Open / WPA2-PSK / WPA3-SAE / PMF 握手，保持 3 分钟 CircleCI 零外网构建且零内存泄漏。
3. **iOS 16.7.16 原生体验**：发布 `IO80211Controller` → `IONetworkInterface`（`en0`, `IO80211InterfaceRole="Infrastructure"`, `newUserClient()` 返回 `kIOReturnUnsupported` 引导 `IO80211.framework`/`wifid` 走 `SIOCGA80211`/`SIOCSA80211` + `KEV_IEEE80211_CLASS`），配合 `configd` 自动 DHCP，原生「设置 → 无线局域网」可用且无需 Skywalk。
4. **零回退与可切换**：保持 `ADT_DISPCC` 字节不变；新增 `sweeticnss=0/1/2` / `sweetwifi=0/1` 启动开关；确保 UFS LUN 0/4/5 零非授权写入、`0 [ERROR]`、`PSCI-2b` 96% C4 深睡与 `MDSS CORE` GDSC 塌缩零回退；每阶段配齐宿主机 ASan/UBSan + 变异测试。

---

## 3. 分阶段里程碑（`W0` → `W6`）

| 里程碑 | 目标与交付内容 | 实机验收标准 | 状态 |
|---|---|---|---|
| **`W0`：WLFW / TFTP / DMS MAC 全量只读侦察 + `/arm-io/icnss` ADT** | ① 解除 `IOQcomPIL` `qrtr-svc` 32 条打印上限（改 64 条看全 MPSS 44 服务，确认 `SERVREG_NOTIF 66:46081@0:2` 在线、`WLFW 69` 尚未发布）；<br>② 在 `IOQcomModemServices` 限频打印被拒 TFTP 路径，查清 `0257` `tftp-err=19`（6 条预期 `/readwrite/*` + **13 条 `wlanmdsp.mbn` 4 MiB 整文件加载路径失败**）；<br>③ 增强 `queryModemDms()`（超时重试 `mfr="QUALCOMM INCORPORATED"`；实锤 `DMS 0x005c` 为 `NOT_PROVISIONED`，反汇编 `wififtmd` 定位 `LUN 0 ftm@0x6000`）；<br>④ 在 `mk-mh2lm-mdss-adt.py` 添加 `/arm-io/icnss`（`0x18800000/0x800000` + 12 路 level-high CE SPI `446..457`），新增零写只读版 `IOQcomICNSS.{h,cpp}`。 | `0257`（`57175f1`）实机 `sweetlog-0257-0.bin` 5,163 行、0 真错、`IOQcomICNSS` 0 写就绪（`SID 0x640/1 free=1 free-cb=52 free-smr=88`）。 | ✅ 实机闭环（`0257`） |
| **`W1`：TFTP 范围读取 + GLINK 64-intent 唤醒 `wlan_pd`/`WLFW (69)` + `SweetRPMh` 4 路 VRM + `IOQcomICNSS` SMMU/MSA/SCM/CAP/QDSS/PDR** | ① `IOQcomFatVolume::readFileRange` + `IOQcomGLINK` 64-intent 池与 `inUse` 等待修复 `wlanmdsp.mbn` TFTP 传输；<br>② 单写者 `SweetRPMh::requestVrmRailByName`（严格白名单 `ldoa1`/`ldoa7`/`ldoc2`/`ldoc11`，硬拒绝 `ldoc10`）；<br>③ `IOQcomICNSS` 实现 `ftm@0x6000` MAC、`SERVREG_NOTIF` PDR、`SMMU 0x0640/0x1`、`WLFW 0x20/0x2d/SCM/0x2e/0x24`、4 路 VRM + `QMP qdss=1/0` 与关机回收；<br>④ `0261`/`0262` 统一异步服务就绪接口 `IOQcomServiceReady.h`（零 `IOSleep` 轮询、`SMEM` 异步等 `TCSR` 后发布、全仓 15 个 `IOQcom*` 单例严格先就绪再发布）并修复 `IOQcomSCM` 不中止 `QCOM_SCM_INTERRUPTED` 会话。 | `0262`（`06c7a19`）实机 `sweetlog-0262-0.bin` 0 真错全通：`TCSR` → `SMEM tcsr=1` → `adsp/modem pas-auth` → `tftp-rrq-done 4057088B` → `WLFW 69@0:299` → `ftm-mac 98:b8:ba:13:5d:44` → `SMMU 5/8` → `MSA 2段` → `chip=0x30224` → 4 路 VRM `ACTIVE ACK` → `qdss=1` → `w1-ready`。 | ✅ 实机闭环（`0260`–`0262`） |
| **`W2`：QMI `WLFW (0x45)` 握手 + 只读 ext4 `vendor_a` BDF → `FW_READY_IND`** | 实现纯只读 ext4 单文件读取器 `ioQcomExt4ReadFile()` 从 LUN 0 `vendor_a:/etc/wifi/GLOBAL/bdwlan.bin` 加载 LG G8X 原厂 26,328 B BDF（`modem_a:/image/bdwlan.bin` 回退）；修正 `wlfw-cap` TLV `0x13` 1 字节 QMI 字符串长度前缀；跑通完整 WLFW 握手（`0x20`/`0x34 HOST_CAP`/`0x2d`/`0x2e`/`0x24`/上电/`0x3b DYN_FEAT`/事件驱动等 `0x2b MSA_READY_IND`/`0x25` 6144 B 分块 BDF/`0x26 CAL_REPORT`/事件驱动等 **`0x21 FW_READY_IND`**/`0x33 MAC_ADDR`）与失败/关机回滚。 | `0263`（`ceab571`）实机 `sweetlog-0263-0.bin` 0 真错 0 警告一次全通：`vendor_a-ext4` 读取 26,328 B BDF → 5 段 `BDF_DOWNLOAD` → `CAL_REPORT` → 收到 `0x2c` 与 **`FW_READY_IND (0x21)`** → `MAC_ADDR 98:b8:ba:13:5d:44` → `w2-ready`。 | ✅ 实机闭环（`0263`） |
| **`W3a`：ICNSS 完整平台桥接（SNOC MMIO + 12 路 CE 硬中断 + 无泄漏 Stage-1 IOVA DMA 池 + `WLAN_CFG 0x23` / `WLAN_MODE 0x22`）** | 在 `IOQcomICNSS` 对外暴露 `ath10k` 所需完整底层桥接：`fProvider->mapDeviceMemoryWithIndex(0)` 映射 8 MiB SNOC MMIO（`0x18800000`）、注册 12 路 GICv3 level-high CE 硬中断（INTID `446..457`，默认屏蔽防风暴）、可合并回收的 `IOQcomIcnssIovaPool`（`0xa0000000`/256 MiB，零泄漏）、QMI `WLFW_WLAN_CFG_REQ (0x23)`（12 CE 管线 + 20 HTC 映射 + 12 Shadow 寄存器）+ `WLFW_WLAN_MODE_REQ (0x22)`（`MISSION=0` → CE 寄存器实读探测 + Stage-1 DMA 分配/释放/SMMU `CB_FSR` 故障位掩码验收 → `OFF=4` 干净回落）。 | `0264`（`11e130b`）实机 `sweetlog-0264-0.bin` 0 真错 0 警告：12 路 CE 硬中断注册、QMI `WLAN_CFG` + `WLAN_MODE=MISSION`、`SNOC MMIO` 实读 `wrap-is=0 ce0-ctrl1=0x80 ce1-ctrl1=0x800`、5.44 GiB PA→`0xa0000000` Stage-1 DMA 分配/释放 `live=0`、`CB_FSR=0x400`（AArch64 FORMAT 位、0 故障位，已补齐 `0xc00001fe` 掩码随 `W3b` 合并）。 | ✅ 实机闭环（`0264`） |
| **`W3b`：原生 WCN3990 SNOC 驱动（CE64 + HTC + WMI-TLV + 首次实机 2.4G/5G 扫网）** | 新增全自包含原生 XNU C++ 驱动 `IOQcomWcn3990.{h,cpp}`（受 `sweetwifi=1` 默认开关控制），基于 `IOQcomICNSS` 暴露的 MMIO / GICv3 level-high CE 硬中断（ISR 内立即屏蔽 → `thread_call` 清 `HOST_IS` 后重开） / 无泄漏 32-bit Stage-1 IOVA DMA，完成 DDR RRI + CE0..CE4/CE8..CE11 64-bit 环初始化、HTC（`READY` → `HTT`/`WMI` `CONNECT_SERVICE` + 信用流控与 trailer 信用回收 → `SETUP_COMPLETE_EX`）、HTT 64-bit（`VER_REQ` `3.62` + `FRAG_DESC_BANK_CFG` + 2048 项 / 2047 预填 `RX_RING_CFG` + `AGGR_CFG`）、WMI-TLV（`SERVICE_READY` → `INIT` → `READY` → `VDEV_CREATE` → `PDEV` 10 项参数与 `SCAN_CHAN_LIST`/`SET_REGDOMAIN` → 22 信道 2.4G/5G `START_SCAN` → `MGMT_RX` 解析 Beacon/ProbeResp → 干净回收）。 | `0276`（`1d6406e`）实机 `sweetlog-0276-0.bin` 0 真错闭环：`pin-connect pwr=0x1 rf=0x822b` → `htt-rx-cfg entries=2048` → `pdev-cfg ok=10/10` → **2.4G (`rx-frm=1,879,936`) 与 5G (`rx-frm=38,113`) RF RX 全通，主动扫网一次扫出 7 个真实 AP**（`-37` 到 `-79 dBm`，`WPA2`/`WPA2/3`），`ce-irqs=97`、`cb-fsr=0x400`（0 SMMU fault）、干净退回 `WLAN_MODE=OFF` 且 0 DMA 泄漏。 | ✅ 实机闭环（`0276`） |
| **`W4`：802.11 STA（Open / WPA2-PSK / WPA3-SAE / PMF）+ HTT64 数据面 + BSD `en0`** | **`W4a`（`0277`）**：常驻 `MISSION` 运行时（`sweetwifi=1` 默认常驻、`sweetwifi=2` 保留单次扫网回退）、完整 64-bit HTT 数据面（`TX_FRM` 64 槽零映射发送 / `TX_COMPL_IND` / `PEER_MAP`/`UNMAP` / `SEC_IND` / `RX_IN_ORD_PADDR_IND` O(1) 回填 + 802.11→Eth2 解封）、WMI-TLV STA 10 条关联/密钥/断链命令、基于仓内 BearSSL 的 `IOQcomWpaCrypto.{h,cpp}`（HMAC-SHA1/256、AES-CMAC-128、PBKDF2、PRF/KDF-384、RFC3394 Key Unwrap、EAPOL M1–M4 + 30ms M4 排空）与 26 信道 2.4G/5G 扫描（保存完整 Beacon IE 供 `W5` 直用）；<br>**`W4b`**：挂接 BSD `en0` `ifnet`（`IFNET_SUBFAMILY_WIFI`/`IFM_IEEE80211`）+ `IO80211Controller`/`IONetworkInterface` 注册，接入真机 IP 收发与 WPA3-SAE/PMF。 | `W4a` 宿主机全套 RFC/IEEE 向量 + 模拟 AP 4-way 握手 + HTT64 收发 + 变异测试全杀，实机常驻 `w4a-ready live=1` 且 0 真错/0 SMMU fault；`W4b` `en0` 实机成功连上路由器并收发 IP 包。 | 🚧 进行中（`W4a` `0277`） |
| **`W5`：iOS 16.7.16 `IO80211Controller` + `SIOCGA80211`/`SIOCSA80211` + `wifid`/`configd`** | 注册 `IO80211Controller` → `IONetworkInterface`（`en0`, `newUserClient` 回退 ioctl），实现完整 iOS 16.7.16 `SIOCGA80211`/`SIOCSA80211` 与 `KEV_IEEE80211_CLASS` 异步事件，打通 `wifid` + `configd` 自动 DHCP。 | iOS 16.7.16 原生「设置 → 无线局域网」正常开关、扫网、输密码连网、状态栏 Wi-Fi 图标与 Safari/App 上网全通！ | ⬜ 待启动 |
| **`W6`：息屏低功耗 + 崩溃自愈 + PSCI-2b C4 深睡零回退** | 接入 `IOPMrootDomain` 电源管理、完善 `SMP2P "wlan"`/`REJUVENATE` 恢复与热卸载，长稳与多轮息屏/亮屏回归测试。 | 多轮息屏亮屏零断流、零内存泄漏、`PSCI-2b` C4 深睡与 `MDSS CORE` GDSC 无明显回退。 | ⬜ 待启动 |
