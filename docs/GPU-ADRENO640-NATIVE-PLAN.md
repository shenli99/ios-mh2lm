# MH2LM 原生 GPU（SM8150 Adreno 640 + Native Metal）总计划

> **状态**：✅ **全部闭环（`G0`–`G6` 原生 Adreno 640 + Native Metal 全部实机 0 真错闭环，Wi-Fi `W8` 128 MiB 双向压测通过）**
> **制定日期**：2026-12-14
> **前置基线**：`0299`（`32ecd51`，[sweetlog-0300-0.bin](../../logs/sweetlog-0300-0.bin)）已 100% 实机 0 真错闭环显示零拷贝 `D1–D4`、平台电源/SMMU（含 `gpu-smmu @ 0x02ca0000`）/QUPv3/`PSCI-2b`（96.7% C4 深睡）、UFS `U0–U4`、异核 IPC + PIL `H0–H5`/`P0–P4`、原生 Wi-Fi `W0–W7b`（`W7c` 宿主机全杀）与 `SweetKeyStore` 跨重启持久化。
> **硬件与参考**：LG G8X 原厂 `boot_a.bin` / `dtbo_a.bin` / `vendor_a.bin` 实机提取真值 + `ref/android_kernel_lge_sm8150` + `ref/hakios-xnu-kernel` + `ref/hakios-metal` + `ref/nx789j-hakios-ios26` + `ref/hackios-redmi-k90-annibale`。
> **说明**：本计划取代早期面向 `guacamole` 的历史调研 [GPU-ADRENO640.md](GPU-ADRENO640.md)。

---

## 1. 架构路线：100% 原生内核驱动 + 原生 Metal（直出 Adreno A6xx PM4）

坚持“底层平台单写者 + 纯原生 XNU C++ 内核驱动 + 原生用户态 Metal 插件”路线，不引入 LinuxKPI，也不在常规主路径叠 Vulkan 翻译层：

```
iOS 16.7.16 未修改系统栈 (QuartzCore / backboardd / SpringBoard / WebKit / Metal.framework)
   │  MTLCreateSystemDefaultDevice()  <-- IOKit 发现 IOAcceleratorES ("sgx") 的 MetalPluginName / ClassName
   ▼
原生 Metal 插件 (HakiosMetal.bundle / HakiosMetal.m + hakios-metal C++ 核心，适配 Adreno 640 0x06040001)
   │  • Apple AIR (.metallib) -> NIR (AIR frontend) -> Adreno ir3 机器码（进程内直编）
   │  • 直出 Adreno A6xx PM4 命令流（Sysmem / GMEM 3D Render、Compute、2D Blit、MRT、Blend、Depth、FB Fetch）
   │  • 吸收 nx789j 实证：iOS 线性对齐封顶 64 B、in-flight IOSurfaceIncrementUseCount、只读 HOST_IMPORT 免重复刷缓存
   ▼  IOConnectCallStructMethod + IOConnectMapMemory64 (msm_drm 兼容 ABI + 0x7d hostBuffer + 0x7e surfaceBuffer)
原生 XNU 内核驱动 (IOQcomGpuCC + IOQcomAdreno640 + IOQcomAdrenoUserClient)
   │  • 单写者平台复用：IOQcomSMMU (gpu-smmu) + IOQcomIommuDomain + IOQcomSCM (PAS 13)
   │                    + SweetRPMh (gfx.lvl/cx.lvl/mx.lvl/BCM) + IOQcomQMP (gpu_noc_wa) + 只读 ext4 (vendor_a)
   │  • 真硬中断：GIC SPI 300 (GPU Fence/Fault)、SPI 304/305 (GMU HFI/AO)、SPI 674/681..688 (GPU SMMU)
   │  • 零拷贝显示同步：SweetSurface::drawn GPU Fence 接入 SweetFramebuffer (D1–D4) 零撕裂扫出
   ▼
SM8150 V2 Adreno 640 (0x06040001, 1 MiB GMEM, GMU + HFI v2 + SQE + ZAP PAS 13)
```

> **ABI 兼容性红利**：内核 `IOUserClient` 采用与 `hakios-xnu-kernel` (`hakios.gpu.cpp`) / `nx789j` (`RedwoodGPU.cpp`) 一致的 `msm_drm` struct-method + `0x7d/0x7e` 扩展接口。主线直走 **`hakios-metal` 原生 Adreno A6xx PM4**（专为 Adreno A6xx + iOS 16 设计、无 Vulkan 翻译开销、CoreAnimation 39/39 VS + 95/95 FS 实证通过），同时内核 ABI 也天然兼容 `Turnip`/`metal2vulkan` 用于交叉验证或按需补充。

---

## 2. LG G8X（`mh2lm` / SM8150 V2）Adreno 640 硬件与固件真值表

> 以下全部真值均已从 `ref/android_kernel_lge_sm8150` 及本机 `lgg8x_backup/{boot_a,dtbo_a,vendor_a}.bin` 只读交叉核实，特别标出了 **5 项 LG G8X / SM8150 V2 关键硬件差异**（直接照抄 SM8150 V1 或 SC7280/A642L 必踩坑）。

### 2.1 MMIO 窗口与中断

| 模块 | 基址 | 大小 | GIC SPI → INTID | 关键说明 / 真源 |
|---|---:|---:|---|---|
| **Adreno 640 核心 (RBBM/CP/3D)** | `0x02c00000` | `0x40000` (256 KB) | SPI `300` → **INTID `332`** | `chipid = 0x06040001` (SM8150 V2)，GMEM = **1 MiB** (`sm8150-gpu.dtsi:70-75`) |
| **CX DBGC** | `0x02c61000` | `0x800` | — | `cx_dbgc` |
| **GMU CSRs (GX/TCM/CX/RSCC/AO)** | `0x02c6a000` | `0x30000` (192 KB) | HFI SPI `304` → **`336`**<br>AO SPI `305` → **`337`** | 相对 GPU 偏移 `0x1a800` dwords；内含 ITCM `0x02c6d000` (16 KB)、DTCM `0x02c71000` (16 KB)、RSCC `0x02c8d000`、AO `0x02c8ec00` |
| **GPUCC (`clock_gpucc`)** | `0x02c90000` | `0x9000` (36 KB) | — | `gpu_cc_pll1` (`+0x100`), `gpu_cc_gmu_clk_src` (`+0x1120`), CX/GX GDSC (`+0x106c`/`+0x100c`) |
| **GPU SMMU (`kgsl_smmu`)** | `0x02ca0000` | `0x10000` (64 KB) | Global SPI `674` → **`706`**<br>CB0..7 SPI `681..688` → **`713..720`** | **已在 `/arm-io/gpu-smmu` 注册 (`S5`)**；8 个 CB (`+0x8000`, stride `0x1000`)；`qcom,protect = <0xa0000 0xc000>`；SID：`gfx3d_user=0x0/0x401` (CB0)、`gfx3d_secure=0x2/0x400`、`gmu_user=0x4/0x400`、`gmu_kernel=0x5/0x400` |
| **GMU PDC CFG (SM8150 V2)** | **`0x0b290000`** | `0x10000` | — | **⚠️ 关键差异 #1**：V2 生产硅片覆盖 V1 (`0x0b280000`)，且 A640 PDC TCS CMD2 地址为 `0x30090`（非 A630 的 `0x30080`） |
| **GMU PDC SEQ (SM8150 V2)** | **`0x0b490000`** | `0x10000` | — | **⚠️ 关键差异 #1**：V2 生产硅片覆盖 V1 (`0x0b480000`)；SM8150 无 `pdc_in_aop`，首次冷启必须由主机灌入 RSCC + PDC SEQ + PDC CFG ucode |
| **GCC GPU 时钟页** | `0x00171000` | `0x1000` | — | `CFG_AHB +0x04`、`MEMNOC_GFX +0x0c`、`SNOC_DVM_GFX +0x18`、`DDRSS_GPU_AXI +0x154`；另需 GCC `+0x52004` bit 15/16 (`GPLL0`) 与 `+0x8c010` (`IREF`) |
| **QFPROM Speed-Bin Fuse** | `0x00780000` | `0x6fff` | — | `+0x4130` 掩码 `0xe0000000 >> 29`（Bin 0 最高 `585 MHz`，Bin 1 最高 `675 MHz`） |
| **ZAP 保留内存 (`pil_gpu_mem`)** | **`0x99915000`** | **`0x2000` (8 KB)** | — | **⚠️ 关键差异 #2**：LG G8X `dtbo_a.bin` (`fragment@12`) 将通用 SM8150 的 `0x98715000` 覆盖为 **`0x99915000`**！PIL **PAS ID = `13` (`0xd`)** |

### 2.2 LG G8X 关键电源与固件真值（⚠️ 差异 #3 / #4 / #5）

1. **⚠️ 关键差异 #3 — `gpu_cx_gdsc` 必须经 AOP QMP 邮箱上电**：
   - 当 `0x02c9106c` (`gpu_cx_gdsc`) 处于 `SW_COLLAPSE` 时，SM8150 **不能**直接写寄存器清 `SW_COLLAPSE`，而是通过我们已上线的 `IOQcomQMP` 发送 96 字节消息 **`"{class: clock, res: gpu_noc_wa}"`**，再轮询 `PWR_ON (BIT 31)`（`gdsc-regulator.c:232-257`）。
2. **⚠️ 关键差异 #4 — SM8150 必须走完整 GMU 启动（无合法 GMU-less 路径）**：
   - `gpucc-sm8150.c` 不暴露 `GPU_CC_PLL0`/`gx_gfx3d_clk_src`（由 GMU 接管 GX PLL0、GX GDSC 与 OPP 调频）；ARC 资源名为 **`"gfx.lvl"`**、`"cx.lvl"`、`"mx.lvl"`；SM8150 V2 OPP 档位为 `257 / 345 / 427 / 499.2 / 585 (/ 675) MHz`（`LOW_SVS=64 .. NOM=256 / NOM_L1=320`）。
3. **⚠️ 关键差异 #5 — `vendor_a:/firmware/` 自带全部 4 份原厂固件，且 `a640_gmu.bin` 含 DRAM ICACHE/DCACHE 段**：
   - 全部 4 份固件位于 **LUN 0 `vendor_a`（ext4）`/firmware/`**，可直接用我们已实机验证的纯只读 `ioQcomExt4ReadFile()` 零 RAM 盘加载：
     - `/firmware/a630_sqe.fw`：**`32,304 B`**（A640 CP SQE 微码）
     - `/firmware/a640_gmu.bin`：**`37,680 B`**（ITCM 3 段 + **ICACHE `0x04000` `14,936 B`** + DTCM 2 段 + **DCACHE `0x57000` `776 B`** —— ICACHE/DCACHE 必须映射进 `gmu_kernel` SMMU CB！）
     - `/firmware/a640_zap.mdt`：**`6,860 B`**（ELF 头 + 签名表，供 `PAS_INIT_IMAGE(13)`）
     - `/firmware/a640_zap.b02`：**`1,968 B`**（可执行 ZAP Shader，拷入 `0x99915000` 供 `PAS_AUTH_AND_RESET(13)`，商用熔断机必须通过 `CP_SET_SECURE_MODE(0)` 退出上电默认安全态）

---

## 3. 现有底座盘点与增量缺口

| 能力 | 现有状态（`mh2lm` 已闭环） | GPU 阶段增量需求 |
|---|---|---|
| **GPU SMMU (`0x02ca0000`)** | `IOQcomSMMU` (`S5`) 已在 ADT 与内核注册，具备 `copyGpuController()`、`watchGpuController()` 与 `activateDeferredHardware()` | 扩展 `IOQcomIommuDomain` 支持**内核特权页**（不设 `AP_UNPRIV`，用于 GMU/Ring/SQE）及按 CB/SID 绑定 `gmu_kernel` (`0x5/0x400`) 与 `gfx3d_user` (`0x0/0x401`)；注册 GPU SMMU 故障中断 SPI 674/681..688 |
| **TrustZone PIL (`PAS 13`)** | `IOQcomSCM` 已内置 `kIOQcomPasZap = 13u` 与完整 `pasInitImage`/`pasMemSetup`/`pasAuthAndReset`/`pasShutdown`（含 `SCM_INTERRUPTED` 重入） | 新增 1 条 `SCM_SVC_MP` (`0xC`) `CP_SMMU_APERTURE_ID` (`0x1B`) 辅助（若后续开启每进程 TTBR0 切换） |
| **RPMh ARC / BCM 查表** | `SweetRPMh` 已有 `requestArcFloorByName()` 与 `copyBCMInfo()` (`SH0`/`MC0`/`ACV`/`CN0`) | 暴露只读 `copyArcLevelTable("gfx.lvl"/"cx.lvl"/"mx.lvl")` 供 GMU 构造 `HFI_PERF_TABLE` 与 `HFI_BW_TABLE` |
| **AOP QMP 邮箱** | `IOQcomQMP` (`/arm-io/aop-qmp`) 中断驱动已在线 | `IOQcomGpuCC` 调用 `sendMessage("{class: clock, res: gpu_noc_wa}")` 唤醒 `gpu_cx_gdsc` |
| **`vendor_a` 只读 ext4** | `ioQcomExt4ReadFile()` 已在 `IOQcomICNSS` 实机闭环 | 抽离为公共只读工具 `IOQcomExt4.{h,cpp}`，供 Wi-Fi (`bdwlan.bin`) 与 GPU (`a640_gmu.bin`/`a630_sqe.fw`/`a640_zap.*`) 共用 |
| **GPUCC & GCC GPU 时钟** | `IOQcomGCC` 尚未纳入 `0x00171000` / `0x52004` / `0x8c010`；尚无 `IOQcomGpuCC` | 新建单写者 `IOQcomGpuCC`（对齐 `IOQcomDispCC` 架构）与 `IOQcomGCC` GPU 门控接口 |
| **IOSurface & Framebuffer** | `SweetSurface`（独立像素 `memory` + 状态 `state`）与 `SweetFramebuffer`（D1–D4 零拷贝直扫）已闭环 | `SweetSurface` 增加 `drawn` GPU Fence 槽位与 `waitDrawn(timeoutMs)`；`SweetFramebuffer` 翻页前调用等待零撕裂；发布 `IOAcceleratorES ("sgx")` |

---

## 4. 核心安全红线与工程门禁

1. **严格单写者与零轮询**：绝不旁路 `IOQcomSMMU`、`IOQcomSCM`、`SweetRPMh`、`IOQcomQMP`、`IOQcomGCC` 裸写寄存器；零 `IOSleep()` 盲等（全部采用 `IOQcomServiceReady.h` 异步等待与 GICv3 真硬中断完成）。
2. **可切换与零回归**：新增启动开关 `sweetgpu=0`（完全关闭）/ `1`（仅内核自检后回退休眠）/ `2`（常驻运行时并发布 `IOUserClient`）/ `3`（叠加发布 `MetalPluginName`）；保持 `ADT_DISPCC` 字节不变，保证 **0 真 `[ERROR]`**、LUN 0/4/5 零写入、`PSCI-2b` C4 深睡、MDSS GDSC 塌缩与 Wi-Fi `W0–W7` 零回归。
3. **强制测试与本地 3 秒迭代**：每阶段配齐宿主机 ASan/UBSan + 变异测试全杀 + CircleCI `require_marker` 校验；默认本地 Linux 编译（3–15s）打包单 `4.75g` 镜像并以 `fastboot boot` 实机渐进验收（永不 `fastboot flash`）。

---

## 5. 分阶段里程碑（`G0` → `G6`）

| 里程碑 | 目标与交付内容 | 实机验收标准 | 状态 |
|---|---|---|---|
| **`G0`：只读零写勘测 + ADT + `IOQcomExt4` 抽取** | ① 将 `ioQcomExt4ReadFile()` 从 `IOQcomICNSS` 抽离为公共 `IOQcomExt4.{h,cpp}`；<br>② 在 `mk-mh2lm-mdss-adt.py` 新增 `/arm-io/gpucc` (`0x02c90000`) 与 `/arm-io/adreno-gpu`（核心/GMU/V2 PDC/QFPROM/SPI 300/304/305/ZAP `0x99915000`），保持 `ADT_DISPCC` 字节不变；<br>③ 在 `SweetRPMh` 暴露只读 ARC 阶梯查询；<br>④ 新增零写 `IOQcomAdreno640` `G0` 侦察：校验 `vendor_a:/firmware/` 全部 4 份固件字节/头结构（含 `a640_gmu.bin` 7 个 block 解析）、只读 QFPROM speed-bin、`cmd-db` `gfx.lvl`/`cx.lvl`/`mx.lvl`/BCM 表、`gpu-smmu` 到达态。 | **`0300`（`f0aa5c9` / [sweetlog-0301-0.bin](../../logs/sweetlog-0301-0.bin)）一次实机 0 真错、0 写入全绿闭环**：<br>• QFPROM `raw=0x101300a5` → **`bin=0`（最高 `585 MHz`）**<br>• ARC：`gfx.lvl` `11@0x30050`、`cx.lvl` `8@0x30000`、`mx.lvl` `8@0x30010`、`xo.lvl` `4@0x30090`<br>• BCM：`SH0@0x5003c`、`MC0@0x50000`、`ACV@0x5000c`、`CN0@0x500a8`<br>• 4 份原厂固件全过：`a630_sqe.fw` `32,304 B` (`ver=0x016ee190`)、`a640_gmu.bin` `37,680 B` (`7 blks`, `itcm=14892/ic=14936/dtcm=6964/dc=776`)、`a640_zap` `6860+1968 B` (`memsz=0x7b0 ≤ 0x2000`) | ✅ 已闭环 |
| **`G1`：`IOQcomGpuCC` + `gpu-smmu` 激活 + GMU 冷启动与 GX 点亮** | ① 实现单写者 `IOQcomGpuCC`（`cx.lvl=64` + `GCC_GPU_MISC/GPLL0` → AOP QMP `gpu_noc_wa` 唤醒 `gpu_cx_gdsc` → `GCC_GPU_MEMNOC/SNOC_DVM/DDRSS_GPU_AXI` → `200 MHz` GMU RCG + CX 分支时钟）；<br>② 激活 `gpu-smmu` (`activateDeferredHardware()`)，扩展 `IOQcomIommuDomain` 支持 `PRIV` 与 `EXEC`（`icache_mem`），绑定 `gmu_kernel` (`SID 0x5/0x400`, CB1) 映射 5 块 DMA；<br>③ 灌入 GPU RSCC + SM8150 V2 PDC (`0x0b290000`/`0x0b490000`, A640 `0x30090`) ucode → 加载 `a640_gmu.bin` → 释放 CM3 收到 `0xBABEFACE` → HFI v2 握手（`FW_VER`/`PERF_TBL`/`BW_VOTE_TBL`/`ECP=0`/`CORE_FW_START`/`GX_BW_PERF_VOTE`/`START`）点亮 GX 域并读出 `RBBM_STATUS`；<br>④ 对称执行 `HFI_PREPARE_SLUMBER` + RSCC 休眠 + SMMU/GPUCC 完整拆解与 `PSCI-2b` 深睡回归。 | **`0305`（`285d8d0` / [sweetlog-0306-0.bin](../../logs/sweetlog-0306-0.bin)）实机 0 真错闭环**：<br>• `GPUCC cx-on`：`qmp-wa=1`，`gdsc=0x222001->0xf8228000`，`gmu=0x4221`，`mem=0x221`，`ddr=0x1`<br>• `gpu-smmu-active`：`smrs=6 cbs=5 gr-half=0x8000 scr0=0x200406`，0 fault (`fsr=0x0/0x400`)<br>• V2 PDC `pdc-en=0x80000001`，GMU CM3 **`init=0xbabeface`**<br>• HFI v2 全步通过：`hfi=0x20000001`，**`fw=0x20000105`**，`gx-on pwr=0x0 rbbm=0x1 st3=0x0`<br>• 干净退场：`slp=0xc0`，`cx-off writes=18`，`PSCI-2b` C4 深睡零回归（`cl-warm=5003 cl-err=0`） | ✅ 已闭环 |
| **`G2`：ZAP (`PAS 13`) + SQE + PM4 Ring + SPI 300 硬中断 Fence + Hang 恢复** | ① 绑定 `gfx3d_user` (`SID 0x0/0x401` CB0，`sqe_fw` 赋予 `ProtExec`，IOVA 避开 GMEM 置于 `0x10000000..0x10300000`) 映射剥除 4B 头的 `a630_sqe.fw` / 32 KiB Ring / Scratch / Blit 目标；<br>② 经单写者 `IOQcomSCM` 加载认证 `a640_zap.mdt`+`.b02` 到 `0x99915000` (`PAS 13`，GX 复位后复用不重载)；<br>③ 初始化 A640 V2 核心寄存器、12× 64-bit `ADDR_MODE_CNTL`、UBWC 3.0 与 32 项 `CP_PROTECT` → 启动 SQE → `CP_ME_INIT` + `CP_SET_SECURE_MODE(0)` 退出安全态 → `CP_MEM_WRITE(0x600dc0de)` + `CACHE_FLUSH_TS \| IRQ` 触发 **GIC SPI 300 (`INTID 332`) 真硬中断 Fence**（含粘滞错误位防风暴屏蔽）；<br>④ 跑通 64×64 BGRA8888 硬件 2D `CP_BLIT` 纯色填充并验证完整 GMU-aware Hang Recovery（`CM3_SYSRESET` + GBIF halt + `RBBM_SW_RESET_CMD` + `gpu_gx_gdsc` 断电 + 绕过 `skip-disable` 塌陷 `gpu_cx_gdsc` → 冷重启 GMU/RSCC/SMMU/SQE → Fence 3 `0xCAFEBABE`）。 | **`0308`（`aa780ad` / [sweetlog-0309-0.bin](../../logs/sweetlog-0309-0.bin)）实机 0 真错闭环**：<br>• `zap-auth result=0 pas=13 base=0x99915000 span=0x1000`<br>• `cp-fence1 result=0 trust=0 mw=0x600dc0de f=1 irq=1 st=0x100000`<br>• `blit-2d result=0 f=2 px=4096/4096 sample=0x78123456 irq=2`<br>• `cx-collapse result=0 gdsc=0x228001 hw=0x5ff4` → 二次 `cm3-boot init=0xbabeface` → `hang-recover result=0 magic=0xcafebabe f=3 irq=3`<br>• `g1-ready result=0 fsr=0x0/0x400 slp=0xc0`，`g2-ready result=0 zap=1 trust=0 px=4096 rec=1 cb0=0x400 irq=3`<br>• `PSCI-2b` 多次息屏/亮屏 `cl-err=0` 零回归 | ✅ 已闭环 |
| **`G3`：`IOQcomAdrenoUserClient` + `SweetSurface` 零拷贝同步 + Metal 发现** | ① 实现 `IOQcomAdrenoUserClient`（`msm_drm` struct-method ABI：`GET_PARAM`/`GEM_NEW`/`GEM_INFO`/`GEM_CLOSE`/`GEM_SUBMIT`/`WAIT_FENCE`/`SUBMITQUEUE` + `0x7d` 只读免重复 `dc cvac` `hostBuffer` + `0x7e` `SweetSurface` 零拷贝导入 + `IOConnectMapMemory64` WCOMB 映射 + 异步延迟释放队列 + 单客户端内存上限防 OOM）；<br>② 补齐 `SweetSurface::drawn` GPU Fence 并在 `SweetFramebuffer` 翻页前同步防撕裂；<br>③ 发布 `IOAcceleratorES ("sgx")` 与 `MetalPluginName`/`MetalPluginClassName`（受 `sweetgpu=3` 控制）；<br>④ 修复 `gpu-smmu` slumber 唤醒误保留（`30196b5`）及 `IOAcceleratorES` 提前唤醒 `backboardd` 暴露的 `SweetMDSS` 早期 `ClientsBoot` 亮度 DCS 冻结刷新抢跑（`1e2365d`）。 | **`0311`（`1e2365d` / [sweetlog-0312-0.bin](../../logs/sweetlog-0312-0.bin)）实机 0 真错闭环**：<br>• 宿主机 ASan/UBSan + 变异全杀（`G3` 12/12 + `D1` 9/9 + `D2` 7/7 + `D4` 6/6 + `ClientsBoot` 早期亮度回归）<br>• `planID=G3 phase=g3-ready result=0 ib1=1 px=4096/4096 drawn=0 va=0 svc=1/1 metal=0`<br>• 早期 `CoreBrightness 2374` 在 `ClientsBoot` 干净延迟并在 `SWEET PANEL: token=1 complete` 后自动重放（`SWEET MDSS: dcs: rc 0`）<br>• 桌面 60 Hz 零拷贝翻页 `flips=1043 pp-done=1043 timeouts=0 zc-flips=1043 copy-fallbacks=0`，息屏/亮屏 + `PSCI-2b` (`cl-ent=2956 cl-err=0`) 零回归 | ✅ 已闭环 |
| **`G4`：原生 `hakios-metal` 适配 Adreno 640 (`0x06040001`) + 终态 `ir3` 磁盘缓存 + 真机探针全检** | ① 裁剪版 Mesa `25.0.7` 13 个静态编译器/布局库双端本地构建（`tools/build-mh2lm-mesa.sh`，纯 ARMv8.2-A）；<br>② `gpu/hakios-metal` 全量适配 Adreno 640 (`0x06040001`, `a6xx_gen2`, 1 MiB GMEM, `gmemBase=0x00100000`, `fibers_per_sp=8192`, `instr_cache_size=64`, `has_lpac=false`, `indirect_draw_wfm_quirk=true`, `highest_bank_bit=15`)，61 份内嵌着色器固件重编为原生 A640 机器码；<br>③ 加固终态 `ir3` 磁盘缓存（`.stage` + `.kernel` 256 分桶、`.tmp.<pid>.<tid>.<seq>` 原子落盘、CRC32 校验、`schema+chipId` 键、默认 `HAKIOS_METAL_LISTING=0`、`64 MiB` 软淘汰预算、iOS 三级路径回退）；<br>④ 配套部署 `sweet-deployd` + `sweet-ctl.py` 远程调试/秒推/`pull-log` 通道，并修复 `SweetSurface` 多平面 `bytesPerRow` 偏移 (`0x10`) 与 `plane[0]` 继承。 | **`0313`（`db4287d` / [sweetlog-0316-g4pass.bin](../../logs/sweetlog-0316-g4pass.bin) / [g4-probe-0313-final.txt](../../logs/g4-probe-0313-final.txt)）实机 `282 / 282`（`0 failures`、`FAULTS 0`、`0` 内核真错）全绿闭环**：<br>• 宿主机常规 / **ASan** / **TSan** 全量 **`261 / 261 PASS`**；iOS 探针 `LC_CODE_SIGNATURE` 完备，759,785 条指令 **`0`** 条 ARMv8.3+<br>• 连续 3 轮全量真机实测均 **`282/282 PASS` (`0 failures`, `FAULTS 0`, `3.36s`)**：CP Copy/Fill、Compute、Texture/Sampler/UBWC、Sysmem+GMEM 12-Tile 3D Draw（`0 pixels differ`）、GMEM Framebuffer Fetch（`6.9 ms` 全屏 4 Draw，提速 34×）、MSAA、Indirect Draw、机上 `AIR→NIR→ir3` 编译实跑（`202 us`）、`IOSurface` BGRA8 + 双平面 `420f` YCbCr（`4096/4096` 精确采样）全过<br>• 跨重启 `/private/var/db/hakios-metal-cache` 256 分桶终态 `ir3` 磁盘缓存命中无损 | ✅ 已闭环 |
| **`G5`：系统级原生 Metal 硬件合成（`backboardd` / Safari `WebKit.GPU`）** | ① 基于 `HakiosMetalCA.m` + `libhakios-metal.a` + 13 个裁剪 Mesa 25.0.7 静态库交叉构建纯 ARMv8.2-A `HakiosMetal.bundle`（8.5 MB，`LC_CODE_SIGNATURE`，0 条 ARMv8.3+ 指令，0 Vulkan 依赖），保留本机 iOS 16.7.16 `QuartzCore.framework/default.metallib`、补齐 `64 B` 线性纹理对齐、3 级沙盒缓存回退及 `/private/var/db/hakios-metal-procs` 动态进程白名单；<br>② 启用 `sweetgpu=3` 默认发布 `MetalPluginName=HakiosMetal`、解锁活跃态 `585 MHz` GPU + `1804 MHz` (7.2 GB/s) LPDDR4X，并在 `SweetSurface.cpp` 将广色域 10-bit `'b3a8'`/`'w30r'`/`'l10r'` 降级为单平面 `'BGRA'` (`bpr=4608`)；<br>③ 修复 `metal_defer` 异步提交与 `SwapEnd` 竞态闪烁、修复息屏/亮屏 `auditScanout()` 在途翻页地址校验与 `fActiveScanoutPA` 复位、彻底消除运行时 `vm_page_find_contiguous(686)` 卡顿并将早期零拷贝池扩至 3 槽；<br>④ 补齐 `debug.sweet_reboot_mode=fastboot`（PM8150 SID 0 `0x088F` EE0 校验写 + IMEM `0x146bf65c=0x77665500`）实现全自动免按键远程重启进 fastboot。 | **`0318`（`cfbcdb1` / [sweetlog-0318-test.bin](../../logs/sweetlog-0318-test.bin)）实机原生 Metal 桌面 + Safari 渲染闭环**：<br>• `backboardd` + `com.apple.WebKit.GPU` + `MobileSafari` 原生 Adreno 640 (`0x06040001`) 硬件渲染，单帧 GPU 耗时 **`4.1–7.9 ms`**（GPU 负载仅 `9–20%`），0 GPU 挂起、0 SMMU fault、0 `vm_page_find_contiguous` 卡顿<br>• 跨重启 `/private/var/db/hakios-metal-cache` 命中，CoreAnimation 专用着色器 1–2 ms 完成加载<br>• 锁屏/桌面/设置颜色与文字正常（修复软渲染红字）、无闪烁、多次息屏/亮屏 `owned resume verified` 恢复正常<br>• Safari 真实网页内容与键盘滑动输入正常渲染（剩余细节：控制栏 `TbimBdinA3Xhfc_Isrc_IsrcM1` 阴影与 3 槽 ZC 专供 `backboardd` 降 `copy-fallbacks` 归入 `G6` 优化）<br>• 远程 `sweet-ctl.py fastboot` 连续 3 轮全自动免按键进 fastboot | ✅ 已闭环 |
| **`G6`：GPU 功耗闭环（GMU Slumber / OPP 动态调频）+ sRGB 色域 + Metal 预热 + Wi-Fi `W8` 压测** | ① 在 `IOQcomAdreno640` + `SweetFBService.inc` 实现息屏 GMU Slumber（`HFI_PREPARE_SLUMBER` + `RSCC` 断电 + `CX` 关闭，保留用户 SMMU 页表支持睡眠态无唤醒映射与按需自唤醒）与亮屏唤醒；<br>② 接入负载感知 OPP 动态调频（`IOQcomAdrenoDvfsState`：`257 ↔ 345 ↔ 499 ↔ 585 MHz` + DDR BW `idx 3 ↔ 5 ↔ 9 ↔ 10`，纯异步 `thread_call_enter_delayed` 空闲降频，零阻塞）；<br>③ 在 `SweetPlatformExpert::processTopLevel()` 运行时将 `/device-tree/product` `artwork-display-gamut` 覆写为 `"sRGB"`（零 ADT 修改）；<br>④ 更新 `HakiosMetal.bundle`：`QOS_CLASS_UTILITY` 后台缓存预热（提前解析 `default.pipelinelib` + 预读 `.stage` 进页缓存）、非调试期安静日志（`metal_verbose=1` 开关）、`hm_ca_nearest` 二级宽松匹配（消除 `nothing of the same kind`）；<br>⑤ 补全宿主机 `test-mh2lm-g6-gpu-pm-dvfs.py`（ASan/UBSan + 6/6 变异全杀）与全套 G0–G3 回归（56/56 变异全杀），并执行 Wi-Fi **`W8` 128 MiB 双向吞吐压测**。 | **`0319`（`54a90e9` / [sweetlog-0319-g6-w8.bin](../../logs/sweetlog-0319-g6-w8.bin)）实机 0 真错闭环**：<br>• **GMU Slumber/Wake**：连续 **5/5 轮**息屏/亮屏 `phase=slumber`/`phase=wake result=0`（`fence=941→942 .. 3647→3648`），0 SMMU fault、0 GPU 挂起<br>• **`PSCI-2b` C4 深睡**：息屏睡眠段 C4 驻留 **`97.54%`**（`161,526/165,605 ms`），全开机累计 **`95.76%`**（`3,843,566/4,013,843 ms`，`fb=0 err=0`），稳过 `>94%` 门禁<br>• **OPP DVFS**：实机 `94+` 次 `257 ↔ 345 ↔ 499 ↔ 585 MHz` + DDR BW 平滑切换，0 HFI 错<br>• **控制中心音量滑块**：实测 0 卡顿 0 延迟满 60 Hz；Safari 0 条 `nothing of the same kind`<br>• **Wi-Fi `W8`**：4 轮 × (16 MiB UP + 16 MiB DOWN) = **128 MiB 双向压测 14.25s 完成**，Phone-RX **`10.28 MiB/s (82.3 Mbps)`**、Phone-TX **`8.06 MiB/s (64.5 Mbps)`**，4/4 SHA-256 逐字节一致，0 断链 0 报错 | ✅ 已闭环 |

---

## 6. `0320`–`0321` 实机体验打磨闭环记录

1. **100% 硬件零拷贝直扫闭环（`0321` / `e7b060e` / [sweetlog-0321-w7c-zc100.bin](../../logs/sweetlog-0321-w7c-zc100.bin)）**：清除旧磁盘缓存 `com.apple.MobileGestalt.plist`（原写死 `ArtworkDisplayGamut="P3"`）后，`backboardd` 原生申请 `'BGRA'` 且永久乒乓复用 2 张显示表面（`id 2/3`），连续 **`7,294 / 7,294` 帧 100% 零拷贝（`copy-fallbacks=0`, `timeouts=0`）**。
2. **亮度滑块 vblank 对齐（`0320`–`0321`）**：在 `SweetMDSS::brightnessAction()` 翻页在途时将 DCS `0x51` 合并延后至 `PP0_TX_DONE` 消隐起点发送（0 µs 翻页阻塞），滑块延迟与卡顿大幅消除。
3. **Safari 网页输入框文字消失根除（`0320`–`0321`）**：在 `SweetSurface`（创建 `bzero` 后与 `trapLock` `gpuDirty` 时 `waitDrawn` + `dc civac`）与 `IOQcomAdrenoUserClient`（`hwCleanCpuCache` 切为 `dc civac`）补齐非一致 SMMU 缓存一致性并去掉重复刷新，输入文字不再消失且首次网页加载恢复即时呈现。
4. **Wi-Fi 设置 `(i)` 图标闪现蓝色方块根除（`HakiosMetalCA.m`）**：修复 `hm_ca_nearest()` 仅按字符串长度差挑中 `TcimA2S1Xhf_Ialp`（在 `RG88`/`LA88` 掩码上读 `.a = 1.0` 画实心蓝块）而非库内现成的 `TcimA2S1Xhf_IgrnCcl`（正确读 `.g` 通道）的匹配缺陷。
