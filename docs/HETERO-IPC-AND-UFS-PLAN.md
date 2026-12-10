# MH2LM 异核通信栈（SCM / SMEM / GLINK / SMP2P / PIL / QRTR / QMI）与 UFS 存储优化总计划

> **状态**：🎉 **全部核心轨道 100% 实机闭环！（Track U `U0–U4`、Track H `H0–H5`、`P0`、`P1` ADSP PAS 1、`0252/0253` TLMM/Touch 治理、`P3` RMTFS/TFTP/PD-Mapper 与终极里程碑 `P4` `0256` MPSS `PAS 4` + 44 QMI 服务 + 真实 RMTFS/TFTP/PD-Mapper + QMI `DMS` 均已实机收官！仅可选扩展 `P2` CDSP/SLPI 按需开启。）**
> **制定日期**：2026-12-09（2026-12-10 评审确认并启动执行，`U0`–`U2` 已实机收口）
> **适用基线**：LG G8X ThinQ（`mh2lm` / Qualcomm SM8150），基于 `0238`（`1540962` / `effd89b`，`D1–D4` 100% 零拷贝显示 + `4.75 GiB` RAM + `PSCI-2b` 96% C4 深睡全部实机闭环）。
> **参考来源**：`ref/hackios-raphael`（同平台 SM8150 异核实机验证经验）、`android_kernel_lge_sm8150`（LG G8X 设备树与保留内存真值）、`COM7_PartitionsList.xml`（LG G8X UFS 多 LUN 分区表）、Linux `ufshcd` / `qcom_scm` / `qcom_glink_smem` / `qcom_q6v5_pas`。

---

## 1. 总体目标与核心架构原则

本阶段计划涵盖三大相互支撑的底层工程：

1. **Track U（`U0–U4`）— 统一 `IOQcomUFS` 驱动重构、性能优化与多 LUN 分区权限控制**
   将当前分裂的 `IOQcomUFSHCI`（轻量壳 + AHIT）与 `sweet_ufs.c`（裸 C 单槽轮询）**合并升级为统一的 ADT `IOService`：`IOQcomUFS`**，对外按 `IOBlockStorageDevice` 语义设计块 I/O 接口（预留未来按需移植 `IOStorageFamily` 的 ~200 行薄适配空间，当前不强行引入 2 万行 `IOStorageFamily` 拖慢主线），`sweet_ufs.c` 瘦身为轻薄 BSD `bdevsw`/`cdevsw` 桥接层；彻底解决 `QD=1`、忙等轮询、描述符双次刷 Cache、缺失 `MNTK_SSD`、单 1 MiB bounce 串行拷贝五大瓶颈；建立 **多 LUN GPT 分区模型 + 默认只读 / `boot-arg` 白名单写保护**，让 PIL 与 RMTFS 安全只读访问 **LUN 4（`modem_a`/`dsp_a`）与 LUN 5（`modemst1/2`/`fsg`/`fsc`）**，告别臃肿 RAM 盘。
2. **Track H（`H0–H5`）— `IOQcomSCM` 与异核共享内存/通信协议栈**
   完整构建 SM8150 异核底座：`IOQcomSCM`（TrustZone SMC64）→ `IOQcomTcsrMutex` + `IOQcomSMEM` → `IOQcomAPCS` + `IOQcomQMP`（AOP 邮箱）→ `IOQcomSMP2P` → `IOQcomGLINK` → `IOQcomQRTR` + `IOQcomQMI`。
3. **Track P（`P0–P4`）— `IOQcomPIL` 通用外设镜像加载器与首批子系统实机点亮**
   先点亮无外部依赖的 **ADSP（PAS 1）** 端到端贯通全栈（并直接为后续音频铺路），再按需验证 **CDSP（PAS 18）/ SLPI（PAS 12）**，随后搭建 **RMTFS / TFTP / PD-Mapper** 服务并点亮 **MPSS（PAS 4）**（为后续 WCN3990 Wi-Fi 与 IPA 4.1 蜂窝铺路）。

### 与 `hackios-raphael` 的四项关键差异（禁止直接照搬！）

| 维度 | `hackios-raphael`（Redmi K20 Pro） | `ios-mh2lm`（LG G8X）设计原则 |
|---|---|---|
| **PIL 保留内存布局** | 接近 stock SM8150（Modem `0x8D800000` 150 MiB，IPA `0x98F00000`） | **LG G8X 整体向高地址偏移 `+0x1200000`（+18 MiB）！** 必须严格使用 LG G8X 真值表（见第 2 节），严禁硬编码 raphael 地址！ |
| **中断 vs 轮询** | GLINK / SMP2P 全程 `1 ms` 定时器轮询，未接 GIC IRQ | MH2LM 已有完整 GICv3 + `IOQcomPDC` + 96% C4 深睡；**UFS / QMP / GLINK / SMP2P 全部接真 GIC SPI 中断**，零轮询唤醒，保住深睡！ |
| **RPMh / 时钟 / SMMU** | PIL 内直接裸写 RPMh TCS1 寄存器 | MH2LM 已有生产级单写者 `IOQcomRPMhCC` / `IOQcomRSCChannel` / `IOQcomSMMU`；**PIL 必须复用现有单写者 `IOService`**，严禁旁路裸写 TCS！ |
| **代码组织与固件来源** | 单文件 6,000+ 行 C，复制粘贴 SMEM/GLINK，固件塞在 RAM 盘 | 按层拆分为标准 ADT 驱动的模块化 `IOService`（`dxb/xnu/iokit/Kernel/arm/`）；固件直接从本机 **UFS LUN 4/5 只读挂载**。 |

---

## 2. LG G8X（`mh2lm`）SM8150 硬件真值速查表

> 所有地址与中断号均已交叉核对 `sm8150-mh2lm_common.dtsi`、真机 DTB 导出（`evidence/p3-transport/memory-map-extraction.md`）与 `COM7_PartitionsList.xml`。

### 2.1 LG G8X PIL 与异核保留内存（与 stock/raphael 的 `+18 MiB` 差异）

| 区域 | 物理基址 | 大小 | PAS ID | 说明 / 与 raphael 差异 |
|---|---|---:|---:|---|
| `hyp_mem` | `0x85700000` | `6 MiB` | — | Hypervisor |
| `xbl_aop_mem` | `0x85E00000` | `1.25 MiB` | — | AOP |
| **`smem`** | **`0x86000000`** | **`2 MiB`** | — | **SMEM v12 共享内存（与 stock 一致）** |
| `removed_regions` | `0x86200000` | `85 MiB` | — | QTEE / TZApps（不可访问） |
| `pil_camera_mem` | `0x8B700000` | `5 MiB` | — | Camera |
| **`pil_wlan_fw_mem`** | **`0x8BC00000`** | **`1.5 MiB`** | — | ICNSS / WCN3990 MSA |
| `pil_npu_mem` | `0x8BD80000` | `512 KiB` | `23` | NPU |
| **`pil_adsp_mem`** | **`0x8BE00000`** | **`34 MiB`** | **`1`** | **LG +8 MiB（stock 26 MiB）— 首批点亮目标** |
| **`pil_modem_mem`** | **`0x8E000000`** | **`160 MiB`** | **`4`** | **LG +10 MiB 且偏移（raphael 为 `0x8D800000` / 150 MiB）** |
| **`pil_video_mem`** | **`0x98000000`** | **`5 MiB`** | **`9`** | Venus（偏移 `+18 MiB`） |
| **`pil_slpi_mem`** | **`0x98500000`** | **`20 MiB`** | **`12`** | SLPI 传感器核（偏移 `+18 MiB`） |
| **`pil_ipa_fw_mem`** | **`0x99900000`** | **`64 KiB`** | **`15`** | IPA FW（raphael 为 `0x98F00000`） |
| `pil_ipa_gsi_mem` | `0x99910000` | `20 KiB` | — | IPA GSI |
| `pil_gpu_mem` | `0x99915000` | `8 KiB` | `13` | GPU Zap Shader |
| `pil_spss_mem` | `0x99A00000` | `1 MiB` | `14` | SPSS |
| **`pil_cdsp_mem`** | **`0x99B00000`** | **`20 MiB`** | **`18`** | CDSP 计算核（偏移 `+18 MiB`） |
| `rmtfs` | **动态 `<4 GiB`** | `2–3 MiB` | — | DMA 分配 + 前后 guard 页，`qcom_scm_assign_mem` 共享给 `VM_MSS` |

### 2.2 SM8150 异核寄存器、门铃位与 GIC SPI 中断表

- **TCSR HW Spinlock #3**：`0x01F43000`（APPS Owner ID = `1`，必须与 XNU `IOLock` 双重加锁）
- **APCS IPC 门铃**：`0x17C00000`，向 **`+0x0C`（`0x17C0000C`）** 写入 `1u << tx_bit`（SM8150 无 IPCC）
- **AOSS QMP MSGRAM**：`0x0C300000`（`0x1000`），APCS TX bit `0`，RX **GIC SPI `389`**（INTID `421`）
- **UFSHCI 中断**：`0x01D84000`，**GIC SPI `265`**（INTID `297`）

| 子系统 | `remote-pid` | GLINK TX Bit | GLINK RX SPI (INTID) | SMP2P TX Bit | SMP2P RX SPI (INTID) | SMP2P `<in, out>` | Wdog SPI | Crash Item |
|---|---:|---:|---:|---:|---:|---|---:|---:|
| **MPSS** | `1` | `12` | `449` (`481`) | `14` | `451` (`483`) | `<435, 428>` | `266` | `421` / `611` |
| **ADSP** | `2` | `8` | `156` (`188`) | `10` | `158` (`190`) | `<443, 429>` | `162` | `423` |
| **SLPI** | `3` | `24` | `170` (`202`) | `26` | `172` (`204`) | `<481, 430>` | `494` | `424` |
| **CDSP** | `5` | `4` | `574` (`606`) | `6` | `576` (`608`) | `<94, 432>` | `578` | `601` |

### 2.3 LG G8X UFS 多 LUN 固件与 NV 分区布局（4 KiB 扇区）及默认权限策略

| LUN | 关键分区 | 大小 | 用途 | 默认写权限 / `boot-arg` 策略 |
|---:|---|---:|---|---|
| **LUN 0** | `userdata` / 持久日志区 | `102 GiB` | iOS rootfs 与 `sweetlog` | **默认只读**；仅在 `ufsrw=1`（兼容 `ufsroot`）或 `ufsrwparts=userdata` 显式授权时可写 |
| **LUN 4** | `modem_a`（FAT）、`dsp_a`、`core_nhlos_a`、`abl_a`/`xbl_a`/`tz_a` | `220M` / `64M` / `170M` | **ADSP / MPSS / CDSP / SLPI / WLAN 签名 `.mdt`/`.bNN` 固件真源** | **默认只读**；引导/安全区（`xbl*`/`abl*`/`tz*`/`hyp*`/`aop*`）硬禁写，拒绝任何写命令 |
| **LUN 5** | `modemst1`、`modemst2`、`fsg`、`fsc` | `2M` / `2M` / `2M` / `128K` | **LG G8X 真机 Modem EFS / RMTFS 基带 NV** | **默认只读**；`fsg` 硬禁写；RMTFS 写入初期落盘至 `userdata` 镜像或 RAM overlay，绝不直写原厂 EFS |

---

## 3. 架构决策与安全红线（所有卡片强制执行）

1. **UFS 统一为 `IOQcomUFS`（暂不移植 `IOStorageFamily`）**：
   - **现状依据**：当前 `dxb/xnu` 与 `hackios-raphael` 均未合入独立 kext `IOStorageFamily`（无 `IOBlockStorageDevice`/`IOMedia` 类）。此刻直接移植约 1.5–2 万行 `IOStorageFamily` 会牵连 `IOService.cpp` / `IOFindBSDRoot` / `hfs_iokit` 并把所有原生 Android 分区作为 `disk0sN` 暴露给用户态 `diskarbitrationd`，风险高且拖慢异核主线。
   - **落地架构**：将 `IOQcomUFSHCI` 与 `sweet_ufs.c` 硬件层合并为单一 ADT `IOService`——**`IOQcomUFS`**（挂载 `/arm-io/ufshci`，唯一持有 MMIO、SPI 265 中断、32 槽位 UTRL、UIC、AH8），其内部 I/O 方法对齐 `IOBlockStorageDevice` 语义（`doAsyncReadWrite` / `doSynchronizeCache` / `reportBlockSize` / `reportMaxReadTransfer` / `reportIsSolidState`），`sweet_ufs.c` 退化为 <200 行轻薄 BSD `bdevsw`/`cdevsw` 桥接。未来确有需要引入 `IOStorageFamily` 时，只需在 `IOQcomUFS` 之上套 ~200 行 `IOBlockStorageDevice` 适配子类，核心零重写。
2. **UFS 分区默认只读 + `boot-arg` 白名单 + 硬件门铃前硬校验**：
   - `IOQcomUFS` 扫描 LUN 0/4/5 GPT 后，**所有分区默认 `writable = false`**。
   - 写权限仅可通过 `boot-arg` 放行：保留兼容 `ufsrw=1`（仅放行 `ufsroot` 指定分区，默认 `userdata`），新增 **`ufsrwparts=<name1>,<name2>,...`** 显式白名单；关键不可恢复分区（`xbl*`/`abl*`/`tz*`/`hyp*`/`aop*`/`fsg` 等）内置**硬禁写黑名单**（忽略 `ufsrwparts`）。
   - **最后一道门铃硬闸**：所有 `WRITE(10/16)` / `UNMAP` / `FORMAT` 在敲 `UTRLDBR` 硬件门铃前强制核查 `(lun, lba, count)` 是否完全落入 `writable == true` 的已授权分区区间，否则直接拒发返回 `EROFS`。
3. **DSP 洁净关机栅栏（防止 SM8150 重载硬复位）**：任何已启动的 DSP 在 `SCM_PAS_SHUTDOWN` 或重载前，**必须**先经 `SMP2P` 发送 `DSP_STOP` 并等到 `DSP_STOP_ACK`；若检测到无 `STOP_ACK` 的陈旧状态，拒绝重载并报错。同时挂接内核 shutdown/panic 钩子确保有序下电。
4. **ARM64 内存屏障与映射规范**：
   - SMEM 与 PIL 保留内存全部使用 `ml_io_map_unmappable(..., VM_WIMG_WCOMB)` 或 `IOMemoryDescriptor::withPhysicalAddress`，绝不挤占 `ml_io_map()` 仅有的 `8 MiB` 窗口。
   - GLINK RX 读 `THEIR_HEAD` 后**强制执行 `dsb ld`** 再读 FIFO 数据。
   - `.mdt` 元数据与 `qcom_scm_assign_mem` 页表传入 TZ 前**强制执行 `FlushPoC_DcacheRegion` + `dsb sy`**。
   - QRTR 的 `node 0` 是合法 MPSS 节点，必须用独立布尔标志 `peer_known` 判断，严禁用 `node == 0` 作为空哨兵。
5. **零回退门禁**：每张卡必须维持 `0 [ERR]` 日志、保留 `ADT_DISPCC` 字节级稳定（新设备节点采用显式 opt-in ADT 标志扩展）、不破坏 `D1–D4` 100% 零拷贝、`4.75 GiB` RAM 与 96% C4 深睡，且每张核心协议卡均配齐 **宿主机单元测试（ASan/UBSan）**。

---

## 4. 分轨道卡片详单

### Track U — `IOQcomUFS` 统一驱动重构、性能优化与分区安全权限（`U0` → `U4`）

> 涉及文件：`dxb/xnu/iokit/Kernel/arm/IOQcomUFS.{h,cpp}`（由 `IOQcomUFSHCI.{h,cpp}` 演进统一）、`dxb/xnu/bsd/dev/sweet_ufs.c`（瘦身为轻薄 BSD 桥接）、`tools/mk-mh2lm-mdss-adt.py`、`tools/tests/test-mh2lm-ufs-*.py`。

| 卡片 | 目标与关键改动 | 实机验收标准（Exit Criteria） |
|---|---|---|
| **U0：UFS 只读诊断 + Bug 修复 + `MNTK_SSD` + 性能基线** | ① 修复 `IOQcomUFSHCI.h:71` `CAP.AUTOH8` 位掩码错位（bit 28 `CRYPTO` → bit 23 `0x00800000`）；<br>② 启动时通过 UIC `DME_GET` 探测当前 UniPro 链路挡位（`PA_TXGEAR`/`PA_RXGEAR`/`PA_ACTIVETXDATALANES`/`PA_PWRMODE`/`HCS`），摸清 ABL 遗留链路状态；<br>③ 补齐 `sweet_ufs_ioctl` 的 `DKIOCISSOLIDSTATE`、`DKIOCGETFEATURES`（配合合理 `DKIOCGETMAXSEGMENTCOUNT*` 避免触发 16 KiB 退化陷阱），让 VFS 点亮 **`MNTK_SSD`**；<br>④ 采集冷启动与读写延迟/吞吐基线数据（P50/P99、IOPS、同步写阻塞统计）。 | 日志打印真实 UniPro Gear/Lanes 与正确 `AUTOH8` 能力；VFS `MNTK_SSD=1` 生效；基线吞吐/延迟落盘；`0 [ERR]`。 |
| **U1：统一 `IOQcomUFS`（`IOService`）+ 多 LUN GPT + `boot-arg` 分区只读/白名单写保护** | ① 合并 `IOQcomUFSHCI` 与 `sweet_ufs.c` 底层硬件逻辑为统一 ADT `IOService` **`IOQcomUFS`**（唯一映射 `/arm-io/ufshci` MMIO，消灭双映射分裂），按 `IOBlockStorageDevice` 语义设计核心接口（`doAsyncReadWrite` / `doSynchronizeCache` / `reportBlockSize` / `reportMaxReadTransfer` / `reportIsSolidState`），`sweet_ufs.c` 瘦身为轻薄 BSD `bdevsw`/`cdevsw` 桥接层（保留 `rd=ufsroot0` 与日志线程）；<br>② 解除 `lun = 0` 硬编码，启动扫描 LUN 0 / 4 / 5 GPT，建立分区对象表，**默认全部只读（RO）**；<br>③ 实现 `boot-arg` 写权限白名单（兼容 `ufsrw=1` + 新增 `ufsrwparts=<name1>,<name2>,...`）与引导/黄金基带区硬禁写黑名单，并在敲 `UTRLDBR` 硬件门铃前强制核验 `(lun, lba, count)` 边界，未授权写入一律拒发返回 `EROFS`；<br>④ 暴露内核只读分区句柄 API（供 `IOQcomPIL`/`RMTFS` 访问 `modem_a`/`dsp_a`/`modemst1/2`/`fsg`/`fsc`），配齐宿主机 GPT + 白名单/黑名单/越界单元测试。 | 真机 `IOQcomUFS` 独占 `/arm-io/ufshci` 并正常挂载 `rd=ufsroot0` 进桌面；成功定位并校验 LUN 4 `modem_a` FAT BPB 头（`0x55AA`）及 LUN 5 `modemst1/fsg` 边界；默认无 `ufsrw` 时全盘只读，带 `ufsrw=1`/`ufsrwparts=userdata` 时仅 `userdata` 可写，黑名单及未授权分区写请求 100% 被门铃闸拦截。 |
| **U2：`IOQcomUFS` 接入 GIC SPI 265 真中断 + 非缓存（WCOMB）描述符 + 日志解耦** | ① 在 `IOQcomUFS` 中使能 `REG_IE`（`UTRCE` + 错误中断），经 ADT 接入 **GIC SPI 265（INTID 297）** `IOInterruptEventSource`（仅在启动早期无中断阶段回退短轮询）；<br>② 将 UTRL / UCD 迁移至 `VM_WIMG_WCOMB`（非缓存写合并）映射，彻底消除每次 I/O 双次刷描述符 Cache；<br>③ 解耦 `sweet_log_thread` 每 10 s 一次的全盘 `SYNCHRONIZE CACHE(10)` 阻塞（改为仅在有脏日志时异步刷盘），消除周期性前台卡顿。 | 实机 `ufs irq_completions > 99%`，零 `delay(1)` 忙等，零 `200 us` 轮询尾延迟；日志线程不再阻塞桌面 I/O；C4 深睡无回退。 |
| **U3：`IOQcomUFS` 32 槽位并发 UTRL 队列（`QD=32`）与直连 Scatter-Gather PRDT** | ① 将全局大锁拆分为极短的槽位位图/门铃提交锁，支持最多 32 个并发 I/O 在硬件 UTRL 并行飞行（支撑 `doAsyncReadWrite` 异步并发）；<br>② 为 32 个槽位分配独立 UCD 与 **直连调用方物理页的 Scatter-Gather PRDT**（超 4 GiB 或非对齐回退 per-slot bounce），彻底消除全局 1 MiB bounce buffer 串行锁与 `buf_map + memcpy`；<br>③ 同步上调 `DKIOCGETMAXSEGMENTCOUNT*` 与聚类大小。 | 真机观测 `max_inflight >= 8` 并发命中；随机/顺序 IOPS 与应用冷启动耗时对比 U0 基线显著提升；长时间读写零数据错乱、零超时复位。 |
| **U4（`0239` 实证高价值！）：UniPro 1-lane → 2-lane 链路升档** | `0239`（`U0`）实机探测实锤：**ABL 仅开启了 `lanes=1/1`（单通道 HS-G3 Rate B），而硬件 `avail=2/2`**，物理链路带宽直接少了一半！本卡在 `IOQcomUFS` 中按 UFSHCI/UniPro 标准序列将 `PA_ACTIVETXDATALANES`/`PA_ACTIVERXDATALANES` 安全升至 `2/2` 并切 `PA_PWRMODE`（附 `ufslanes=1` A/B 开关与超时自动回退），把物理带宽从 `5.8 Gbps` 翻倍至 `11.6 Gbps`。 | 实机 `unipro-probe` 确认 `lanes=2/2`、`tx-g=3 rx-g=3 ser=2 pwr=0x11`；顺序大块读吞吐较 `1/1` 显著提升，休眠/AH8/长时间读写零链路错。 |

---

### Track H — `IOQcomSCM` 与异核共享内存/通信协议栈（`H0` → `H5`）

> 全部按标准 ADT `IOService` 架构新增于 `dxb/xnu/iokit/Kernel/arm/`（如 `IOQcomSCM.{h,cpp}`、`IOQcomSMEM.{h,cpp}`、`IOQcomAPCS.{h,cpp}`、`IOQcomQMP.{h,cpp}`、`IOQcomSMP2P.{h,cpp}`、`IOQcomGLINK.{h,cpp}`、`IOQcomQRTR.{h,cpp}`、`IOQcomQMI.{h,cpp}`），并配有独立宿主机测试套件 `tools/tests/test-mh2lm-hetero-*.py`。

| 卡片 | 核心职责与协议要素 | 实机验收标准（Exit Criteria） |
|---|---|---|
| **H0：`IOQcomSCM`（TrustZone SMC64 标准服务）** | 实现 Qualcomm SiP SMC64 调用框架（`0x42000000` 常规 / `0xC2000000` Fast Probe）、`SCM_INTERRUPTED (1)` 抢占会话重试循环（`x6 = session`）、间接参数缓冲（`>4` 参自动落物理页 + `FlushPoC` + `dsb sy`）、序列化锁；<br>封装核心接口：`isCallAvailable`、`pasIsSupported`、`pasInitImage`、`pasMemSetup`、`pasAuthAndReset`、`pasShutdown`、`assignMem`（`svc=12, cmd=0x16`，支持 `VM_HLOS/VM_MSS/VM_WLAN/VM_CE`）。 | **纯只读实机验收（零状态变更）**：成功查询 `IS_CALL_AVAILABLE` 与 `PAS_IS_SUPPORTED` 覆盖 PAS ID `{1(ADSP), 4(MPSS), 9(Venus), 12(SLPI), 13(Zap), 15(IPA), 18(CDSP)}`，全部返回预期支持状态，零 EL3 异常。 |
| **H1：`IOQcomTcsrMutex` + `IOQcomSMEM`（共享内存与硬件互斥锁）** | ① `IOQcomTcsrMutex`：映射 TCSR 硬件自旋锁 #3（`0x01F43000`），实现 XNU `IOLock` + TCSR HW Lock（owner=`1`）双重加锁与超时保护；<br>② `IOQcomSMEM`：通过 `ml_io_map_unmappable(0x86000000, 2 MiB, VM_WIMG_WCOMB)` 映射 SMEM，解析 v12 `$TOC` 与 `$PRT` 分区（含 Global / APPS↔MPSS / APPS↔ADSP / APPS↔SLPI / APPS↔CDSP），实现 `getItem()` 与 `allocItem()`（支持创建不存在的 GLINK item `478`/`479`）。 | **纯只读实机验收**：校验 SMEM v12 魔数与 `$TOC` 校验和，打印现存各分区目录与全局项（如 SoC info / version），宿主机全覆盖模拟分配器/越界测试通过。 |
| **H2：`IOQcomAPCS` + `IOQcomQMP`（门铃分发器 + AOSS QMP 邮箱）** | ① `IOQcomAPCS`：封装 `0x17C0000C` 门铃原子写服务，供 QMP / GLINK / SMP2P 统一注册与敲门；<br>② `IOQcomQMP`：映射 MSGRAM `0x0C300000`（`4 KiB`），接入 APCS TX bit `0` 与 **GIC SPI 389（INTID 421）真中断**，完成 AOP `LIAM` v1 握手，提供异步/同步 JSON 消息发送接口（`load_state`、`qdss` 等）。 | 实机与 AOP 完成 `LIAM` 双向链路握手（由 SPI 389 触发，零轮询），发送无副作用只读/幂等状态请求并收到 AOP ACK，深睡唤醒后链路不丢失。 |
| **H3：`IOQcomSMP2P`（跨核状态位与关机栅栏）** | 实现通用 SMP2P 协议服务（ADT 描述四条边：MPSS `SPI 451/<435,428>`、ADSP `SPI 158/<443,429>`、SLPI `SPI 172/<481,430>`、CDSP `SPI 576/<94,432>`）；<br>支持发布本地 entry（`master-kernel`：`STOP`、`SSR_ACK`）与订阅远端 entry（`slave-kernel`：`FATAL`、`READY`、`HANDOVER`、`STOP_ACK`、`SHUTDOWN_ACK`），内置 **强制 `STOP → STOP_ACK` 关机栅栏**。 | 实机在 SMEM 中安全初始化本地 SMP2P 输出条目并完成四条边 SPI 注册（未起 DSP 时零误中断）；宿主机完整状态机与栅栏拒绝重载单测 100% 通过。 |
| **H4：`IOQcomGLINK`（IRQ 驱动的 GLINK-SMEM 传输层）** | 实现多边 GLINK-SMEM 传输服务（MPSS `SPI 449`、ADSP `SPI 156`、SLPI `SPI 170`、CDSP `SPI 574`）：<br>① APPS 侧通过 `IOQcomSMEM` 分配 item `478`（32 B desc）+ `479`（16 KiB TX FIFO），绑定远端 `480`（RX FIFO）；<br>② RX 读 `THEIR_HEAD` 后强制 `dsb ld`；<br>③ 完整实现 `VERSION`、`OPEN`/`OPEN_ACK`、`RX_INTENT`、`RX_DONE`（含 `INTENT_REUSE`）、分片 `TX_DATA_CONT` 重组、`CLOSE`、流控与服务名路由（`"IPCRTR"`、`"apr_audio_svc"`、`"PMIC_RTR_ADSP_APPS"`）。 | 宿主机双向环回 + 分片 + 乱序 + 满 FIFO 压力测试（ASan/UBSan）100% 通过；真机预注册通道表且在无远端时零唤醒，等待 Track P 实核联动。 |
| **H5：`IOQcomQRTR` + `IOQcomQMI`（内核路由器与 QMI 协议框架）** | ① `IOQcomQRTR`：多边内核 QRTR 路由器，挂接 `IOQcomGLINK` 的 `"IPCRTR"` 通道，支持多远端节点（显式 `peer_known` 正确处理 MPSS `node 0`）、v1/v2 报文头、`NEW_SERVER`/`DEL_SERVER`/`BYE`/`RESUME_TX` 控制包与本地服务表；<br>② `IOQcomQMI`：净室实现 QMI 报头 + TLV 编解码器、事务匹配（`txn_id` + 超时重试）、Client（请求/指示）与 Server（分发回调，服务 RMTFS/TFTP/PD-Mapper）抽象。 | 宿主机完整模拟多节点 QRTR 路由（含 `node 0`）+ QMI TLV 编解码/模糊测试（fuzz）+ RMTFS/DMS 协议回放 100% 通过。 |

---

### Track P — `IOQcomPIL` 与首批异核子系统实机点亮（`P0` → `P4`）

> 依赖 Track U（U1 多 LUN 读）+ Track H（H0–H5 全栈），所有加载器严格复用现有 `IOQcomRPMhCC` / `IOQcomSMMU` 单写者。

| 卡片 | 目标与关键改动 | 实机验收标准（Exit Criteria） |
|---|---|---|
| **P0：`IOQcomPIL` 通用加载器 + FAT/ELF-MDT 加载引擎** | ① 内核只读 FAT16/32 解析器，直接从 `U1` 的 LUN 4 `modem_a` 读取 `image/<fw>.mdt` + `<fw>.bNN`（支持缓存/校验，绝不塞进 RAM 盘）；<br>② 通用 ELF32/64 分段加载器：强制校验物理区间完全落入 **LG G8X 精确保留内存表**（防越界写穿 XNU 内存），逐段写完后 `FlushPoC` + 关键头回读校验；<br>③ 标准 PAS 生命周期状态机：`QMP load_state=on` → `IOQcomRPMhCC` 代理投票（`cx.lvl`/`xo.lvl`/`mss.lvl`）→ `SCM pasInitImage` → `pasMemSetup` → ELF 搬运 → `pasAuthAndReset` → 等待 `SMP2P READY` / `HANDOVER` → 解除代理投票；<br>④ 注册关机/Panic 钩子执行 `SMP2P DSP_STOP → STOP_ACK → pasShutdown → QMP load_state=off`。 | 宿主机 ELF 越界拦截 + FAT 解析 + 状态机故障注入测试 100% 通过；真机完成 `adsp.mdt` / `modem.mdt` 干跑解析与只读校验（暂不触发 `authAndReset`），核实所有段完美落入 LG G8X `0x8BE00000` / `0x8E000000` 区间。 |
| **P1：首核实机点亮 — ADSP（PAS 1，`0x8BE00000`, `34 MiB`）** | 最小风险端到端验证整个异核通信栈（ADSP 无需 RMTFS/TFTP/IPA！）：<br>① 从 LUN 4 `modem_a` 加载 `adsp.mdt` + `.bNN` 并执行 `pasAuthAndReset(1)`；<br>② 验证 **SMP2P `SPI 158`** 收到 `ADSP READY` + `HANDOVER`；<br>③ 验证 **GLINK `SPI 156`** 自动握手并打开 `"IPCRTR"`、`"apr_audio_svc"`、`"PMIC_RTR_ADSP_APPS"`；<br>④ 通过 **QRTR + QMI** 列出 ADSP 广播的 QMI 服务（如 `PDR` / `Audio` / `Battery`），并验证干净关机重载循环（`STOP → STOP_ACK → SHUTDOWN`）无 SoC 硬复位。 | **里程碑验收**：ADSP 成功认证启动并稳定运行 >10 分钟；全链路真中断零轮询；收到 ADSP QRTR `NEW_SERVER` 列表；干净关闭再二次重启不触发硬件看门狗；96% C4 深睡保持正常。 |
| **P2（可选 / 轻量扩展）：CDSP（PAS 18）或 SLPI（PAS 12）验证** | 复用同一套 `IOQcomPIL` 配置表点亮 `cdsp`（`0x99B00000`, `20 MiB`, `SPI 574/576`）或 `slpi`（`0x98500000`, `20 MiB`, `SPI 170/172`），验证多子系统并发 GLINK/QRTR 路由与传感器/计算核就绪。 | 双 DSP 同时在线，QRTR 正确区分双远端节点服务表，零资源冲突。 |
| **P3：MPSS 核心伴生服务（RMTFS + TFTP + PD-Mapper）** | 在 `IOQcomQRTR` + `IOQcomQMI` 之上实现 MPSS 启动必需的三大主机侧服务：<br>① **PD-Mapper**（QMI `service=42`）：响应 `wlan/modem` 保护域映射查询；<br>② **RMTFS**（QMI `service=14`）：从 LUN 5 **只读**加载 `modemst1/2` / `fsg` / `fsc` 到 `<4 GiB` DMA 共享内存（带 guard 页），经 `IOQcomSCM::assignMem(VM_HLOS → VM_HLOS\|VM_MSS)` 授权；写入初期落入 RAM/userdata overlay，**严禁直写原厂 LUN 5**；<br>③ **TFTP**（QRTR `service=4096`）：只读代理 LUN 4 `modem_a` / `vendor_a` 中的 `wlanmdsp.mbn`、`mcfg` 等文件。 | 宿主机协议仿真 + 真机动态共享内存 `assignMem` 授权测试通过；三大服务成功注册到本机 QRTR 服务表。 |
| **P4：MPSS 实机点亮（PAS 4，`0x8E000000`, `160 MiB`）** | ① 从 LUN 4 `modem_a` 加载 `modem.mdt` + `.bNN` 到 LG G8X `0x8E000000`（`160 MiB`）并启动 `pasAuthAndReset(4)`；<br>② 处理启动期 RMTFS / TFTP / PD-Mapper 请求，收到 **SMP2P `SPI 451`** `READY` + `HANDOVER` 后安全撤回 `mss.lvl` 代理投票；<br>③ 验证 **GLINK `SPI 449`** + **QRTR（`node 0`）** 发现 `DMS`、`UIM`、`NAS`、`WLFW/ICNSS` 等关键服务，并执行一次基础 QMI 查询（如 `DMS_GET_DEVICE_REV_ID`）验证真双向 QMI 通信！ | **终极里程碑验收**：MPSS 认证启动、RMTFS/TFTP 正常服务、QRTR 收到 `DMS`/`WLFW` 服务公告、QMI `DMS` 查询返回本机基带版本，且支持干净 `DSP_STOP` 关机；为下一阶段 WCN3990 Wi-Fi 与 IPA 4.1 蜂窝彻底扫清障碍。 |

---

## 5. 推荐推进顺序与阶段里程碑

为了最大化单次刷机收益、严格控制变更半径并降低排障复杂度，推荐按 **四阶段（Phase 1 → Phase 4）** 推进：

```mermaid
flowchart LR
    subgraph P1["Phase 1：统一 IOQcomUFS + 提速 + 分区安全（立即可感知）"]
        U0["U0: UFS 诊断/Bugfix/MNTK_SSD"] --> U1["U1: 统一 IOQcomUFS + 多 LUN/boot-arg 写保护"]
        U1 --> U2["U2: SPI 265 中断 + WCOMB"]
        U2 --> U3["U3: QD=32 + SG-PRDT"]
    end
    subgraph P2["Phase 2：TZ 与共享内存底座（纯只读起步）"]
        H0["H0: IOQcomSCM (只读探针)"] --> H1["H1: TcsrMutex + SMEM v12"]
        H1 --> H2["H2: APCS + QMP (SPI 389)"]
    end
    subgraph P3["Phase 3：异核协议栈 + ADSP 首核点亮"]
        H3["H3: SMP2P (真中断 + 关机栅栏)"] --> H4["H4: GLINK-SMEM (真中断)"]
        H4 --> H5["H5: QRTR + QMI 框架"]
        H5 --> P0["P0: IOQcomPIL + FAT/ELF"]
        P0 --> P1C["P1: ADSP (PAS 1) 实机闭环!"]
    end
    subgraph P4["Phase 4：多核扩展与 MPSS 闭环"]
        P2C["P2: CDSP/SLPI (可选)"] --> P3C["P3: RMTFS / TFTP / PD-Mapper"]
        P3C --> P4C["P4: MPSS (PAS 4) + DMS/WLFW 闭环!"]
    end
    U1 -.->|"提供 LUN 4/5 固件与 NV"| P0
    U3 --> H0
    H2 --> H3
    P1C --> P2C
```

### 为什么推荐「先 Track U（U0–U3），再 Track H + Track P」？
1. **双重收益**：UFS 优化（`MNTK_SSD` + 中断化 + `QD=32`）立刻大幅改善 iOS 日常响应、应用启动和开机速度，且改动范围完全局限在存储子系统，零影响显示/功耗。
2. **解耦依赖**：`U1` 打通 LUN 4 `modem_a` 只读访问后，Track P 不需要做任何临时 RAM 盘打包黑魔法，可以直接走最终架构。
3. **小步快跑**：每张卡片控制在 1 次 CircleCI 自动构建（~3.5 分钟）+ 1 次实机 `fastboot boot` 验证，问题定位半径始终锁死在单模块内。
4. **备选并行方案**：如果希望更快看到 TrustZone/SMEM 跑通，也可以先做 **`U0 + U1`**（修完 bug + 拿到 LUN 4/5 读权限），再穿插 **`H0 + H1`**（SCM + SMEM 只读探测），随后回到 **`U2 + U3`** 冲刺 UFS 性能，再一路打通 `H2 → P1 → P4`。

---

## 6. 进度总览（活跃跟踪）

| 卡片 | 轨道 | 状态 | 实机基线 / 备注 |
|---|---|---|---|
| `U0` | Track U | ✅ 已闭环（`0239`） | `4c6488a` / `sweetlog-0239-0.bin`（`7,998` 行，0 真错）：`cap=0x1587031f`（`ah8=1 cs=1`）、`MNTK_SSD=1`（`max-segs=64`）、实锤 **ABL 仅开 `lanes=1/1`（`avail=2/2`, HS-G3B）** 与 **首启 10 s 读 `734.6 MiB` 大锁争用高达 `81.21` 线程·秒（`13,563` 次阻塞，均等 `6.0 ms` vs 实际读 `277 us`）** |
| `U1` | Track U | ✅ 已闭环（`0240`） | `47ecc9a` / `sweetlog-0240-0.bin`（`6,437` 行，0 真错）：统一 `IOQcomUFS` 独占 `/arm-io/ufshci`（0 写启动）、`sweet_ufs.c` 彻底零 MMIO 瘦身、实机扫出 **`parts=100(l0=31,l4=64,l5=5)`**、`rw=1` 仅 `userdata` 可写（99/100 只读）、**LUN 4 `modem_a=1(fat=1)`** 校验通过、**LUN 5 `efs=4`**（`modemst1/2`/`fsg`/`fsc`）全定位 |
| `U2` | Track U | ✅ 已闭环（`0241`） | `f363c48` / `sweetlog-0241-0.bin`（`7,830` 行，0 真错）：GIC SPI 265（`INTID 297`）直通硬中断 **`irq-cmds=39,489 / irqs=39,489`（精确 1:1 零杂散、`99.975%` 真中断完成、`spur=0 err=0`）** + 64 KiB 非缓存 WCOMB 描述符（`wcomb=1`，零描述符刷 Cache）+ `boot-15s` 整簇掉电跃升至 `3,669 ms`（+2.8×） |
| `U3` | Track U | ✅ 已闭环（`0242`） | `b8d9964` / `sweetlog-0242-0.bin`（`43,917` 行，0 真 `[ERR]`）：32 槽位并发 UTRL **`max-inflight=25`**（`qd=32`, `slot-waits=0`）、大锁争用 **`lk=0/0ms`**（较 `U0` 基线 `81.21` 线程·秒 **100% 归零**！）、直连零拷贝 SG-PRDT **`sg=39,580/1,510,884KB` (`1.44 GiB`, `98.5%` 零拷贝命中)** + `1,378` 次多槽合并中断（`spur=0 err=0`） |
| `U4` | Track U | ✅ 已闭环（`0243`） | `f02c775` / `sweetlog-0243-0.bin`（`43,867` 行，0 真 `[ERR]`）：实机 **`conn=2/2`** 一次升档 **`lanes=1/1->2/2 gear=3/3 ser=2 pwr=0x11 upmcrs=1`**（物理带宽 `5.8 → 11.6 Gbps` 翻倍！）、并发打满 **`max-inflight=32/32`**（`slot-waits=1`、`lk=0/0ms`）、`sg=37,813/1,405,748KB`（`98.55%` 零拷贝）、`83.2%` 命令 `<500 us` 完成；**Track U 100% 收官！** |
| `H0` | Track H | ✅ 已闭环（`0244`） | `ea1514c` / `sweetlog-0244-0.bin`（`5,780` 行，0 真 `[ERR]`）：`smc64=1`、**`avail=0x3f`**（全部 6 个 PIL/MP 调用均受 LG G8X TZ 支持）、`dma=0xc446c000 writes=0`；实锤 SM8150 TZ 特性：`PAS_IS_SUPPORTED (0x0207)` 对 7 个 ID 均返回 `0`（与 LG 官方 `subsys-pil-tz.c` 不调用 `0x0207` 及 `hackios-raphael` 实测一致），Track P 不以此为前置拦截 |
| `H1` | Track H | ✅ 已闭环（`0244`） | `ea1514c` / `sweetlog-0244-0.bin`：`IOQcomTcsrMutex` `0x1f40000/0x20000 locks=32 owner3=0 writes=0`；`IOQcomSMEM` `0x86000000/2048KB ver=0xc0000(v12) toc=17 items=625 gprt=1(712KB/679KB) pmask=0x12e(5: MPSS/ADSP/SLPI/CDSP/TZ) soc137=1(252B) writes=0`（WCOMB 映射） |
| `H2` | Track H | ✅ 已闭环（`0245`） | `edef6d7` / `sweetlog-0245-0.bin` & `0245-1.bin`（2/2 次不同匹配顺序全绿，0 真 `[ERR]`）：`IOQcomAPCS`（`0x17c00000 +0x0c` 0 写启动）+ `IOQcomQMP`（`0x0c300000 magic=0x4d41494c ver=1 ubox=0xc0/104 mbox=0x128/728`）在 APCS 先/后两种时序下均完成 **`handshake result=0 state=open intid=421 irq-en=1 tx-rings=3 rx-irqs=4 wakes=2 polls=0`**（纯 SPI 389 真中断零轮询）；同步实锤 `PAS=1` `0x0207` STD/FAST 均返回 `(0, 0)` |
| `H3` | Track H | ✅ 已闭环（`0246`） | `ae372bd` / `sweetlog-0246-0.bin`（`4,649` 行，0 真 `[ERR]`，0 杂散中断）：`IOQcomQMP` 异步 `thread_call` 握手一次通过（`handshake result=0 state=open intid=421 tx-rings=3 rx-irqs=4 wakes=2 polls=0`）；**`IOQcomSMP2P`** 首次真机验通 `IOQcomTcsrMutex #3` + `IOQcomSMEM::allocItem()` 写穿全部 4 个私有分区（`428/429/430/432`）并接入 4 条 GIC 边沿 SPI（`483/190/204/608`）：**`planID=H3 phase=ready result=0 mode=2 edges=4 irq=0xf out=0xf existed=0 in=0 rings=0`** |
| `H4` | Track H | ✅ 已闭环（`0247`） | `3e1c4c3` / `sweetlog-0247-0.bin`（`4,633` 行，0 真 `[ERR]`，0 杂散中断）：**`IOQcomGLINK`** 4 边 SMEM `478`/`479`（MPSS/ADSP/SLPI/CDSP 共 64 KiB TX FIFO）与 `IOQcomSMP2P` 零冲突并发通过 `IOQcomTcsrMutex #3`，接入全部 4 条 GIC 边沿 SPI（`481/188/202/606`，全机 9/9 条异核 SPI 全注册零杂散）：**`planID=H4 phase=ready result=0 mode=2 edges=4 irq=0xf smem=0xf rx=0 tx-sz=16384 rings=0`** |
| `H5` | Track H | ✅ 已闭环（`0248`） | `97f04a8` / `sweetlog-0248-0.bin`（`4,629` 行，0 `[ERR]`，0 `SError`，0 杂散中断）：**`IOQcomQRTR`** 零轮询绑定全部 4 条 GLINK `"IPCRTR"` 边（`planID=H5 phase=ready result=0 local-node=1 edges=4 bound=0xf chan=IPCRTR rings=0`），`IOQcomQMI` 客户端/服务端/TLV 引擎全栈宿主机验通含 MPSS `node 0` 路由；**Track H（`H0–H5`）100% 收官！** |
| `P0` | Track P | ✅ 已闭环（`0249`） | `41689a3` / `sweetlog-0249-0.bin`（`5,037` 行）：LUN 4 `modem_a` 只读挂载 `fat=16 clus=16384 image-files=442 writes=0`；**4/4 颗 LG G8X 真机子系统固件 100% 匹配 LG `+18 MiB` 保留内存表**：`adsp`（`PAS 1`, `0x8be00000/0x2200000`, `segs=14(13)`）、`modem`（`PAS 4`, `0x8e000000/0xa000000`, `segs=31(28)`）、`slpi`（`PAS 12`, `0x98500000/0x1400000`, `segs=19(18)`）、`cdsp`（`PAS 18`, `0x99b00000/0x1400000`, `segs=10(7)`），`ok-mask=0xf writes=0`！ |
| `P1` | Track P | ✅ 已闭环（`0251`） | `6f8ad6b` / `sweetlog-0251-0.bin`（`43,743` 行，ADSP 点亮后 0 错 0 杂散）：**LG G8X 首颗异核 DSP（ADSP `PAS 1`）一次全链路实机点亮！** `cx.lvl=384` 单写者代理投票（`mx/mmcx untouched`）→ `QMP load_state=on` → `SCM pasInitImage/pasMemSetup(0x8be00000/0x2200000)/pasAuthAndReset(1)` → `SMP2P SPI 158` `ready=1 handover=1 fatal=0 bits=0x6` → `cx.lvl=0` 撤票 → `GLINK SPI 156` + `QRTR node=5` 发现 **8 个在线 QMI 服务**（`SSCTL=43`、`SERVREG/PDR=66`、`SYSMON=51`、`TMD=24`、`769`、`1058`、`15×2`）；ADSP 在线期间全 8 核保持 **`1,496,478` 次真实 C4 掉电（`1,707.3` 核·秒）与 `4,331` 次整簇 `D1+C4`（`73.7 s`）**！ |
| `P2` | Track P | ⬜ 待启动 | CDSP / SLPI 多核验证（可选） |
| `P3` | Track P | ✅ 已闭环（`0254`） | `36cca24` / `sweetlog-0254-0.bin`（`6,360` 行，0 真错）：PD-Mapper（`64:0x101`, `modem_a-jsn`, 在线 ADSP `node=5` 实机完成 3 次真实 QMI `0x0021` 查询！）+ RMTFS（`14:1`, LUN 5 4/4 `efs-kb=6272`, `pa=0xc8934000`, TrustZone `assignMem` 一次通过 `assign=1`, `disk-writes=0`）+ TFTP（`4096:1`, `wlanmdsp.mbn=4057088B`, `scratch=2`, `disk-writes=0`） |
| `P4` | Track P | ✅ 已闭环（`0256`） | `ecf45fe` / `sweetlog-0256-0.bin`（`6,146` 有效行，0 真错，0 告警）：**MPSS（`PAS 4`, `0x8E000000`, `160 MiB`）全链路实机点亮！** `cx.lvl=384` + 独立 `SweetAppsRequestArcNamedFloor` `mss.lvl`（`0x30060 level=8`）单写者投票 → `QMP load_state=on` → `SCM pasInitImage/pasMemSetup/pasAuthAndReset(4)` 全 `0` → `SMP2P SPI 451` `ready=1 handover=1 fatal=0 bits=0x6` → `mss.lvl=0`/`cx.lvl=0` 干净撤票（`xo.lvl` 零冲突）；**在线 MPSS (`node=0`) 跑通 RMTFS 读 4,096 / RAM 写 8,192 扇区（`rmtfs-err=0`, `disk-writes=0`）+ TFTP `server_check.txt`（`ram-only=1`）+ 7 次 PD-Mapper 查询（含 `wlan_pd`）+ 发现 44 个在线 QMI 服务（`rx-irqs=149 rx-pkts=83`）+ QMI `DMS`（`port=72`, `model="0"`, `opmode=5` LPM）**；触控与 `MDSS CORE` GDSC 深睡零回退！ |
