# MH2LM 原生音频子系统与震动驱动总计划（`V0–V2` + `A0–A6`）

更新：2026-12-18  
状态：**🚀 正在实施（`V0–V1` 已实机闭环，下一步 `A0` ADSP APR 探测）**  
前置基线：**`0408`（`full-source`，`B0–B7` 原生基带/4G/VoLTE/IOKit 标准化 100% 闭环，`G0–G6` GPU/Metal、`W0–W8` Wi-Fi、`P0–P4` ADSP/MPSS PIL、`U0–U4` UFS 全绿）**

---

## 1. 目标与总体策略

本计划分两条高内聚、可独立验收的主线轨道，在 LG G8X ThinQ（`mh2lm`，SM8150）上补齐**原生触感震动（Haptics）**与**原生音频子系统（系统音频 + 听筒/双扬声器 + 麦克风 + VoLTE 通话语音媒体通路）**：

1. **Track V — 原生震动 / 触感驱动（`V0–V2`，低风险快赢，建议优先落地）**
   - 打通共享总线 **`qupv3_0 / se4_i2c`（`0x00890000`，TLMM GPIO 51/52）**，率先驱动 LG G8X 真实物理线性马达芯片 **Dongwoon Anatech `DW7800`（I2C `0x59`）**。
   - **架构红利**：`DW7800` 是 **8 kHz 8-bit 有符号 PCM-FIFO 驱动芯片**（86 B 硬件 FIFO，空 FIFO 后 10 ms 自动进待机，无外部使能/复位/中断 GPIO），与 iPhone X（D22AP）iOS 16 `AVHapticServer` 向 `"Actuator"` 输出的 48 kHz 单声道 PCM 触感流天然同构（6:1 抽取 + 软限幅直喂 FIFO），同时可无缝兼容旧版 `"vibrator"` `setProperties` 与 `backboardd` `AppleSPUHapticsAudioDriver`。
   - 同时 `qupv3_0 / se4_i2c` 一旦在 `V0–V1` 验收通过，**所有音频外设（双功放 `CS35L41` `0x40/0x41`、Hi-Fi DAC `ES9218P` `0x48`）全部共用同一条总线**，无需重复建设！

2. **Track A — 原生音频子系统与 VoLTE 语音通路（`A0–A6`）**
   - **关键解耦（大幅降险）**：根据本机实测 `dtbo_a.bin` 与 `vendor_a.bin` 硬件真值，LG G8X 的**底部主扬声器 + 顶部听筒/立体声上扬声器**均为 **双 Cirrus Logic `CS35L41`**（`SEC_MI2S_RX 0x1002`，支持无需私有 Halo DSP 固件的 `PCM Source = ASP` 直通模式），而 **WCD934x（Tavil）SLIMbus** 仅负责**模拟麦克风（`AMIC1/3/4`、`AMIC2`）**与 3.5 mm 耳机通路。
   - 因此播放主线（`A1–A3`：**ADSP APR → `SEC_MI2S` + 双 `CS35L41` → iOS 16 `mediaserverd`/`VirtualAudio.plugin`**）**不阻塞于 SLIMbus / WCD934x**！先出真声（双扬声器 + 听筒 + 音量键），再在 `A4` 攻克 SLIMbus + WCD934x 麦克风录音，最后在 `A5` 打通 VoLTE 通话双向语音媒体流（与已完成 `B6` VoLTE 信令合拢），在 `A6` 收口低功耗/3.5 mm 耳机（含 `ES9218P`）与独立子代理全架构复审。

> **重要硬件纠偏**：早期仓库文档中曾误写 `TFA9872`（LG G8/V50 `alpha`/`beta`/`flash` 机型）及默认假设 PM8150B QPNP Haptics。经直接比对本机 `lgg8x_backup/dtbo_a.bin`（`mh2lm` rev_1.0/rev_b）、`vendor_a.bin` 与 `android_kernel_lge_sm8150` DTS 源码核实：**`mh2lm` 无 `TFA9872`、无 `WSA881x`/SoundWire、不用 PM8150B Haptics**；真实器件为 **双 `CS35L41`（`0x40`/`0x41`）+ `WCD934x`（Tavil）+ `ES9218P`（`0x48`）+ `DW7800`（`0x59`）**。

---

## 2. LG G8X（`mh2lm` / SM8150）实机核验硬件真值表

以下全部物理地址、中断号、GPIO、时钟、供电与 I2C 地址均已从本机 `lgg8x_backup/dtbo_a.bin` + `vendor_a.bin` + `android_kernel_lge_sm8150` 交叉验证：

### 2.1 共享控制总线：`qupv3_0 / qupv3_se4_i2c`

| 项目 | 核验真值 | 说明 / 现有驱动复用 |
|---|---|---|
| Wrapper | `qupv3_0_geni_se@8c0000`（`0x008c0000 / 0x6000`），SMMU SID `0xc3` | 复用现有 `IOQcomQUPv3`（当前仅接入 `qupv3-2`） |
| SE4 控制器 | `qupv3_se4_i2c@890000`（`0x00890000 / 0x4000`），**GIC SPI `605`（INTID `637`）** | 复用 `IOQcomGeniI2C`；`V0` 探测 SE4 固件是 FIFO/IRQ 还是 GSI-only（`gpi_dma0 @ 0x00800000`, GPII `4`） |
| TLMM 引脚 | **`gpio51`（SDA）、`gpio52`（SCL）**，`SOUTH` tile，func `"qup4"`（mux `1`），2 mA，active `bias-disable` / sleep `bias-pull-up` | 经单写者 `TLMMGPIOController` 申请 |
| GCC 时钟 | `GCC_QUPV3_WRAP0_S4_CLK`（id `89`，vote `0x5200c` bit `14`，halt `0x17604`，RCG `0x17608`）；`WRAP_0_M_AHB`（bit `6`，halt `0x17004`）；`WRAP_0_S_AHB`（bit `7`，halt `0x17008`） | 扩展单写者 `IOQcomQupClock`（与 `qupv3_2` 共享 `0x00152000` 投票页时加锁隔离，禁止并发 RMW） |
| 总线挂载器件 | `0x40` `cs35l41_l`、`0x41` `cs35l41_r`、`0x48` `es9218p`、`0x59` `dw7800`（另有禁用节点 `0x43`/`0x0d` 及并联充电芯片 `smb1355`） | **严禁触碰 `smb1355` 等无关地址** |

### 2.2 震动 / 触感器件：Dongwoon Anatech `DW7800`

| 项目 | 核验真值 |
|---|---|
| 器件与总线 | `compatible = "dongwoon,dw7800"`，`qupv3_se4_i2c` 7-bit 地址 **`0x59`** |
| 外部 GPIO / 供电 | **无外部 reset/en/irq GPIO**（`dongwoon,vpwr-on = <0>`，PCB 常供电，FIFO 空 10 ms 自动进低功耗待机） |
| 核心寄存器 | `0x00 IC_INFO`（期望 **`0xF8`**）、`0x01 IC_VERSION`、`0x02 STATUS`、`0x03 FIFO_FULLNESS`（深度 86 B，目标水位 `<80` B）、`0x04 HAPTIC_DATA`（每次 I2C 最多 31 B 样本 payload）、`0x05 SW_RESET`（写 `0x01`）、`0x06 TIMING_SET`（`0x20` = 8 kHz + 10 ms 空载待机）、`0x07 LDO_LEVEL`（**`0x08` = 2.8 V**，初测可用 `0x07` = 2.6 V）、`0x08 HW_RESET_DISABLE`（写 `0x00` 使能输出）、`0x09 PACKET_SIZE` |
| 马达谐振与安全红线 | LRA 谐振点 **`~150 Hz`**（8 kHz 下周期 `53.33` 样本）；有符号 8-bit 振幅 `[-127, +127]`（原厂 8 档 `0,26,46,62,78,94,110,127`）；**硬上限**：单次连续振动不超过安全超时（如 `60 s`，`V1` 初测脉冲 `20–100 ms`），严禁溢出 86 B FIFO，系统息屏/关机/按键中断立即停振 |
| 备注（PM8150B） | PM8150B SPMI `0x3:0xc000` QPNP Haptics 在基础 DTSI 中未显式禁用但**原厂 `mh2lm` 未使用**（`vendor_a` 走 `immvibed` → `/dev/tspdrv` → `DW7800`），禁止盲写 `0xc000` |

### 2.3 双扬声器 & 听筒功放：双 Cirrus Logic `CS35L41`

| 项目 | 核验真值 |
|---|---|
| 器件分配 | `0x40` **`cs35l41_l`**（Left，I2S slot 0）= **底部主扬声器**；`0x41` **`cs35l41_r`**（Right，I2S slot 1）= **顶部听筒（Receiver）兼顶部立体声扬声器** |
| 复位与中断 GPIO | 共享 `reset-gpios` = **TLMM `gpio36`**（active-high，拉低 >=2 ms 再拉高等待 `IRQ1_STATUS4.OTP_BOOT_DONE`，`DEVID = 0x35a40`/`0x35a41`）；Left IRQ = **TLMM `gpio26`**（`LEVEL_LOW` pull-up）；Right IRQ = **TLMM `gpio125`**（`LEVEL_LOW` pull-up） |
| 供电与 Boost | `VA`（1.8 V）与 `VP`（VBAT）为 PCB 常供电（无软件 regulator phandle）；Boost：`4500 mA` / `1000 nH` / `15 uF`，`asp-sdout-hiz = 3` |
| I2S 数据接口 | **`SEC_MI2S_RX`（AFE `0x1002` / `SD1` `0x1010`）** + `SEC_MI2S_TX`（AFE `0x1003`，用于 VMON/IMON 反馈）；`rx-lines = 2 (SD1)`、`tx-lines = 1 (SD0)`；LPASS Master（`CBS_CFS`），`Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT = 0x102`（48 kHz 16-bit BCLK `1.536 MHz` 或 24-bit `3.072 MHz`） |
| TLMM 引脚 | **`gpio126/127`**（`SEC_MI2S` SCK/WS）、**`gpio128`**（`SD0` TX）、**`gpio129`**（`SD1` RX），`SOUTH` tile，func `"sec_mi2s"`（mux `1`），8 mA |
| 路由模式 | 立体声外放：L+R 双开；听筒模式：仅开 R（`Left Switch = 0`, `Right Switch = 1`, `Right PCM Source = ASP`, 低增益保护耳膜！）。**无需 Halo DSP 固件即可 `ASP` 直通出声**；待 `A6` 按需评估是否加载 `vendor_a` 保护校准参数 |

### 2.4 主编解码器与麦克风：Qualcomm `WCD934x`（Tavil）on SLIMbus

| 项目 | 核验真值 |
|---|---|
| 控制器 | `slim_aud`（`qcom,slim-ngd`, `cell-index = 1`）：MMIO **`0x171c0000 / 0x2c000`**，BAM **`0x17184000 / 0x2c000`**；GIC SPI **`163`**（INTID `195`）& **`164`**（INTID `196`）；`apps_smmu` S1 bypass SIDs `0x1b46/0x1b4d/0x1b50`；TLMM **`gpio149..152`**（`SOUTH`, func `lpass_slimbus`） |
| Tavil 寻址与引脚 | PGD `[00 01 50 02 17 02]`、IFD `[00 00 50 02 17 02]`；Reset = **TLMM `gpio143`**（active-high）；IRQ = **TLMM `gpio123`**（32 路虚拟中断） |
| 时钟与供电 | MCLK = **RPMh `RPMH_LN_BB_CLK2`（`"lnbclka2"`，9.6 MHz）**（`quin_mi2s_mclk` 已禁用）；`pm8150_s4`（1.8 V 常开）+ **RPMh `bobc1`（`pm8150l_bob`，3.312 V）**（严禁触碰 `ldoc10`！） |
| 麦克风拓扑 | **全模拟麦（AMIC1–4）**：主/底部通话麦 `AMIC1→ADC1→DEC6→SLIMBUS_0_TX (0x4001)`（BIAS1 `2.7 V`）；3.5mm 耳机麦 `AMIC2→ADC2→DEC1→SLIMBUS_1_TX (0x4003)`（BIAS2 `2.1 V`）；顶部副麦 `AMIC3→ADC3→SLIMBUS_0_TX`（BIAS3 `2.7 V`）；第 3 麦 `AMIC4→ADC4→DEC7→SLIMBUS_0_TX`（BIAS4 `1.8 V`） |

### 2.5 3.5 mm 耳机与 Hi-Fi Quad DAC：ESS `ES9218P`（`A6` 扩展项）

| 项目 | 核验真值 |
|---|---|
| 控制与引脚 | `qupv3_se4_i2c` 地址 **`0x48`**；TLMM **`gpio24`**（`HIFI_RESET_N`）、**`gpio25`**（`HSDET_L` switch）；PM8150 GPIO **`10`**（`HIFI_LDO_SW`）、PM8150 GPIO **`9`**（`HIFI_MODE2` / `hph-sw`） |
| 工作模式 | `reset=L & hph_sw=H` → **低功耗模拟直通**（转发 Tavil `SLIMBUS_6_RX 0x400c` 到 3.5 mm 耳机）；`reset=H & hph_sw=L` → **Hi-Fi Quad DAC**（走 `TERT_MI2S_RX 0x1004` / `TERT_TDM_RX_0 0x9020`，TLMM `gpio131/133/134`）；`reset=L & hph_sw=L` → 待机断开 |

### 2.6 ADSP APR v2 / GLINK 通信与音频 DMA

| 项目 | 核验真值 |
|---|---|
| GLINK 边与通道 | 已在线的 `IOQcomGLINK` ADSP 边（`edge=1`, `remote-pid=2`, APCS bit `8`, GIC SPI `156` / INTID `188`），打开通道 **`"apr_audio_svc"`**（intent `0x200 × 20`） |
| APR 服务 ID | `APR_DOMAIN_APPS = 5` ↔ `APR_DOMAIN_ADSP = 4`：`ADSP_CORE = 0x03`、`AFE = 0x04`、`ASM = 0x07`、`ADM = 0x08`；VoLTE CVD：`MVM = 0x09`、`CVS = 0x0A`、`CVP = 0x0B` |
| SMMU 与 AVTimer | 音频共享内存 ION/DMA：`apps_smmu` SID **`0x1b21`**（mask `0xf`）；AVTimer MMIO `0x170f7000`（LSB `+0x0c` / MSB `+0x10`，`192/10`） |

---

## 3. iOS 16.7.16（D22AP）音频与触感 ABI 架构选型及硬边界

### 3.1 CoreAudio HAL 接入路线对比与决策

iOS 16.7.16 `mediaserverd` 依赖 `/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin`（当前在 `tools/sweet-root-tweaks.py:111` 被移入 `HAL.disabled` 以规避空设备 SIGSEGV）将底层物理设备聚合为系统路由。我们严格解耦**内核 DSP 引擎**与 **HAL 适配层**：

- **核心层（必做，100% 标准 C++ ADT IOKit 内核驱动）**：
  - `IOQcomAPR`（挂在 `IOQcomGLINK` 上，负责 APR v2 路由、`AVCS`/`AFE`/`ADM`/`ASM`/`CVD` 状态机与 ADSP SSR 清理）
  - `IOQcomCS35L41`（挂在 `IOQcomGeniI2CDevice` 上，管理双功放 `0x40`/`0x41` 供电/增益/保护/听筒外放切换）
  - `IOQcomDW7800`（挂在 `IOQcomGeniI2CDevice` 上，管理 `0x59` LRA PCM-FIFO + 安全超时 + 休眠停振）
  - `IOQcomSLIMbus` + `IOQcomWCD934x`（`A4`，管理 `slim_aud` NGD + Tavil AMIC 偏置/MUX/SLIM TX）
  - `IOQcomAudio`（统一协调 AFE/ADM/ASM/CS35L41/WCD934x/DW7800，提供单源低延迟 PCM 环形缓冲与安全音量/静音控制）
- **HAL 适配层（`A3a` 实机探测二选一，零返工）**：
  - **首选路线 A（纯内核 `IOAudio2Device` + `IOAudio2DeviceUserClient`）**：按 D22AP 原生机制直接在内核发布 `IOAudio2Device` 子服务（共享 `EngineStatus` 页，单条 16 B `stp` 原子更新 `sampleTime`/`hostTime`，支持 `StartIO(0)`/`StopIO(1)`/`SetControlValue(2)`/`SetStreamActive(6)`/`SetMultiControlValue(8)`/`SetClientDescription(12)`），无需维护额外用户态 CFPlugIn 二进制。
  - **备选路线 B（薄层 `AudioServerPlugIn` `SweetAudio.driver` → `IOQcomAudioUserClient`）**：若 `A3a` 实测 iOS 16.7.16 `HALS_IOA2Device` 强校验 Apple 私有 entitlement 或私密属性导致无法挂载，则切至经 iOS 16.5 D22AP 社区验证的 `AudioServerPlugIn` CFPlugIn（`/Library/Audio/Plug-Ins/HAL/SweetAudio.driver`），底层仍直连同一个 `IOQcomAudio` 标准 `IOUserClient`（禁止裸 `/dev` 杂项字符设备绕过 IOKit！）。

### 3.2 D22AP `VirtualAudio.plugin` 强制设备契约（缺一不可）

启用 `VirtualAudio.plugin` 时，必须按 D22AP 拓扑暴露以下 UID，否则 `VirtualAudio` 会静默退化到 `Null_Device` 或崩溃：

1. **`"Speaker"`**：48 kHz S16LE 2ch 输出（映射到双 `CS35L41` `SEC_MI2S_RX`）+ 2ch 静默 IV-sense 输入 + `'vlme'` 音量控制（VirtualAudio 保持硬件 0 dB、软件缩放 PCM；同时我们在 `CS35L41` 设安全数字增益上限防烧喇叭）。
2. **`"Hawking"`**（**D22AP 强制依赖**）：1ch 静默输入伴生设备（`'vhaw'`），缺此设备 `VirtualAudio` 拒绝构建扬声器路由。
3. **`"Codec"`**：
   - 1ch 48 kHz S16LE 输入（内置麦，必须暴露 `'slct'`/`'dsrc'` 返回 `'imic'` = `"Bottom"`，有线耳机接入时切 `'emic'`）；
   - 1ch 48 kHz S16LE 输出（内置听筒 Receiver），**必须暴露 element 3 布尔静音控制（`'togl'`/`'mute'`，scope `'outp'`）**——`VirtualAudio` 通过切 element 3 静音（`0` = 听筒工作，`1` = 静音切外放）来联动 `CS35L41_R` 听筒增益与 `CS35L41_L` 开关！
4. **`"Actuator"`**：1ch 48 kHz S16LE 单声道输出 → 直连 `IOQcomDW7800`（6:1 抽取至 8 kHz S8 喂入 86 B FIFO），完整驱动 iOS 16 `CoreHaptics`、`UIFeedbackGenerator`、键盘打字与来电震动！
5. **`"Baseband Voice"`**（`A5`）：1ch 输入/输出（`8000..48000 Hz`，`CanBeDefaultDevice = 0`），对接蜂窝通话语音。

### 3.3 高危坑点与红线（Hard Invariants）

1. **19.2 MHz QTimer vs 24 MHz CoreAudio 时钟**：SM8150 架构计数器为 19.2 MHz，而 iOS `mediaserverd` 按 Apple 24 MHz 估算 `ZeroTimeStamp` 与 `THREAD_TIME_CONSTRAINT_POLICY` 实时配额；`A3` 必须实测 `mach_absolute_time` 换算与 RT 线程约束，消除爆音/欠载。
2. **扬声器/耳膜与马达物理安全**：
   - `CS35L41` 听筒（`0x41`）与主扬声器（`0x40`）出声前先设保守数字增益（如 `-18 dB` 起步），测试音用 `440 Hz` 低幅正弦波（`<= -12 dBFS`），防止破音或热损伤；
   - `DW7800` 固定 `LDO = 0x07/0x08`（2.6–2.8 V），严禁超过原厂 2.8 V，且必须带硬件/软件 `IOTimerEventSource` 看门狗超时强制清零停振。
3. **单写者与平台红线**：
   - **绝对禁止触碰 `ldoc10`**、`UFS LUN 0/4/5` 保持 `disk-writes=0`、永不 `fastboot flash`；
   - `ADT_DISPCC` 逐字节不变（新增 `--qupv3-0` / `--audio` / `--haptics` 显式开关）；
   - `IOQcomQupClock` 扩展 `qupv3_0` 时与 `qupv3_2` 严守单写者并发互斥；
   - **ADSP SSR 协同**：ADSP 异常重启或关机时，`IOQcomAPR` 必须先优雅关闭 ASM/ADM/AFE 流并停止 `CS35L41` I2S，防止关机再进 LG Watchdog。

---

## 4. 分阶段实施路线图

### Track V：原生震动 / 触感驱动（`V0–V2`）

| 阶段 | 核心交付 | 宿主机 + 实机验收标准 |
|---|---|---|
| **`V0`** | **✅ 已闭环（`0410`）— `qupv3_0 / se4_i2c` 原生 GENI FIFO + GIC SPI 605 只读硬件勘测**：<br>1. `mk-mh2lm-mdss-adt.py` 新增 `--qupv3-0`（`ADT_DISPCC` 字节不变），声明 `qup0-clock`、`qupv3-0`（GIC SPI `605` / INTID `637`）、`se4-i2c`（`mode=fifo`, GPIOs 51/52）及 `dw7800@59`、`cs35l41-l@40`、`cs35l41-r@41`。<br>2. 扩展单写者 `IOQcomQupClock`/`IOQcomQUPv3`/`IOQcomGPIDMA` 多 wrapper 支持，并为 `IOQcomGeniI2C` 补齐基于 `IOWorkLoop` + `IOFilterInterruptEventSource` + `IOCommandGate::commandSleep` 的零轮询原生 GENI FIFO 模式与共享总线引用计数 `acquireSession/releaseSession`。<br>3. 实机 `0409` 实锤 `se4-i2c` 为 `proto=3 fw=3 fifoDis=0`（原生 FIFO，免占 SMMU CB），`0410` 纯只读一次验通：**`dw=0/0xf8(v=0x2,st=0,fifo=0,ok=1)`、`csL=0/0x35a40`、`csR=0/0x35a40`、`rest=1/1`**，触控/4G/IPA/温度 `20.75 °C` 零回退。 | 1. [test-mh2lm-v0-qup0-haptics.py](../tools/tests/test-mh2lm-v0-qup0-haptics.py) ASan/UBSan + **`18/18` 变异全杀**。<br>2. `0410` 实机 `0` 写一次验证 `DW7800 (0xF8)` 与双 `CS35L41 (0x35A40)`，时钟/引脚干净归位（`rest=1/1`）。 |
| **`V1`** | **✅ 已闭环（`0412`）— 原生 `IOQcomDW7800` PCM-FIFO 物理震动驱动 + `"vibrator"` & `AppleSPUHapticsAudioDriver`**：<br>1. 标准 C++ ADT `IOService` 匹配 `dongwoon,dw7800`（`IOQcomGeniI2CDevice` 子节点），全 `IOWorkLoop` + `IOCommandGate` + `IOTimerEventSource` 非阻塞 PCM-FIFO 投喂状态机（`SW_RESET → 2 ms → TIMING_SET=0x20/LDO=0x08/HW_RESET_DIS=0x00 → 2 ms → 3 ms 周期 <=31 B FIFO 投喂 → 15 ms 空载宽限自动放手 se4-i2c`），**零 `IOSleep()`**，60 s 硬安全超时。<br>2. 持久化 `IOQcomGeniI2C` FIFO `IOWorkLoop`/`IOFilterInterruptEventSource` 生命周期（在 `start()` 创建、`open/close` 开关中断），彻底消除重复开闭总线时的 `IOWorkLoop::free()` 锁竞态。<br>3. 2 态 `IOPMPowerState`（息屏/关机立即停振、重置硬件态并释放 `se4-i2c` 时钟）与对称子服务：`"vibrator"`（完整支持 `FigVibrator` `hertz_millisecs`/`repeat`/`amplitude` 与 `OSNumber(0)` 急停）+ `AppleSPUHapticsAudioDriver`（`0412` 实机 `backboardd` 启动即匹配并 `open -> 0x0`）。<br>4. 实机 `0412` 三路径零错验收：`sysctl 150 ms`（`1200` 样本）、`FigVibrator` 双脉冲（`+2240` 样本）、`AppleSPUHapticsAudioDriver` `18 ms` 轻触（`+144` 样本）总计 `3584` 样本、`123` 次 I2C 写入、**`0` 错误、`maxFifo=29 (<86)`、每次停止后 `busHeld=0` 且 `rest=1/1`**；`sweet-power-check.py` C4/温度/4G/IPA 全绿。 | 1. [test-mh2lm-v1-haptics.py](../tools/tests/test-mh2lm-v1-haptics.py) ASan/UBSan + **`12/12` 变异全杀**（与 `V0` `18/18`、`B7` `12/12` 全绿）。<br>2. `0412` 实机 `sysctl`/`vibrator`/`AppleSPUHapticsAudioDriver` 三条通路全部 0 错误且总线时钟/引脚自动归位（`rest=1/1`），`backboardd` 自动挂载。 |
| **`V2`** | **D22AP 闭环 `"Actuator"` PCM→LRA 桥接（与 `A3` 联动或先走独立接口）**：<br>1. 实现 48 kHz S16LE 单声道 PCM → 8 kHz S8 6:1 低通抽取 + 直流消除 + 软限幅（纯逻辑无锁环形队列），无缝喂入 `IOQcomDW7800`。<br>2. 接入 iOS 16 `AVHapticServer`（`IODeviceTree:/product/haptics` `closed-loop=1` + 校验 `/Library/Audio/Tunings/D22/Haptics/hapticengineconfig.plist`），并开放 `CoreHaptics` / `UIFeedbackGenerator` / 键盘轻触震动。 | 1. 抽取/限幅算法通过 host 数值精度与变异测试。<br>2. 实机开关静音/控制中心长按/键盘打字触发细腻短促 Taptic 风格触感，连续高频敲击无 FIFO 溢出、无 I2C 阻塞、无掉帧。 |

---

### Track A：原生音频子系统与 VoLTE 语音媒体通路（`A0–A6`）

| 阶段 | 核心交付 | 宿主机 + 实机验收标准 |
|---|---|---|
| **`A0`** | **ADSP `"apr_audio_svc"` 只读探测 + 音频 ADT 节点**：<br>1. `mk-mh2lm-mdss-adt.py` 新增 `--audio`（`ADT_DISPCC` 字节不变），声明 `/arm-io/apr-audio`（ADSP GLINK `"apr_audio_svc"`、SMMU SID `0x1b21`、AVTimer `0x170f7000`）与 `/product/audio` / `/product/haptics` 节点。<br>2. 只读核验 `IOQcomGLINK` ADSP edge 1 打开 `"apr_audio_svc"` 并完成 `AVCS_CMD_ADSP_EVENT_GET_STATE (0x0001290C)` 往返，核实 ADSP 音频服务（`AFE/ASM/ADM/MVM/CVS/CVP`）就绪状态；同步盘点手机 rootfs 下 `/Library/Audio/Tunings/D22/` 原厂调音文件完整性。 | 1. 宿主机 APR 20 B 包头编解码单测通过。<br>2. 实机成功收到 ADSP `AVCS` 就绪应答，0 错误，ADSP 关机/重启零看门狗。 |
| **`A1`** | **原生 `IOQcomAPR` 传输层 + 纯逻辑 `AFE/ADM/ASM` 协议头**：<br>1. 标准 C++ ADT `IOService` `IOQcomAPR`（匹配 `qcom,sm8150-apr-audio`）：基于 `IOWorkLoop` + `IOCommandGate` + 异步 `token` 事务表，**零 `IOSleep()` / 零持锁发送**，注册 ADSP SSR 清理回调。<br>2. 新增纯逻辑头 `IOQcomAprProtocol.h`（APR v2 打包/校验、`AFE_PORT_CMD_SET_PARAM_V2` / `SEC_MI2S` 时钟与格式配置 / `DEVICE_START`、`ASM_CMD_SHARED_MEM_MAP_REGIONS`、`ADM_CMD_DEVICE_OPEN_V5` / `MATRIX_MAP_ROUTINGS_V5`、`ASM_STREAM_CMD_OPEN_WRITE_V3` / `WRITE_V2`）。 | 1. ASan/UBSan + `>= 12` 变异全杀（覆盖端口/token 越界、SSR 中止全部在途请求、内存映射对齐校验）。<br>2. 实机验证 `ASM` 共享 DMA 缓冲通过 `apps_smmu` SID `0x1b21` 映射并成功完成 `AFE` 时钟启动/关闭周期，0 SMMU fault。 |
| **`A2`** | **双 `CS35L41` 功放驱动 + `SEC_MI2S_RX` 硬件发声闭环（首个真声里程碑！）**：<br>1. 新增标准 C++ ADT 驱动 `IOQcomCS35L41`（挂在 `IOQcomGeniI2CDevice`，匹配 `cirrus,cs35l41`）：经 `TLMMGPIOController` 控制共享复位 `gpio36` 与左右中断 `gpio26/125`（`IOFilterInterruptEventSource` 故障/过温保护告警），配置 `ASP` 直通 I2S（slot 0 = Left 底部主扬声器，slot 1 = Right 顶部听筒/上扬声器），2 态 `IOPMPowerState`（空闲自动进休眠断 Boost，防静态漏电与底噪）。<br>2. 配置 TLMM `gpio126..129` 为 `sec_mi2s`，启动 ADSP `SEC_MI2S_RX (0x1002)` + `ADM` + `ASM` 写流，内置保守幅度 `440 Hz` 测试音自检（分别验证左/右声道及听筒模式）。 | 1. `IOQcomCS35L41Regs.h` 纯逻辑寄存器序列与保护限幅通过 ASan/UBSan + `>= 10` 变异全杀。<br>2. **实机验收**：底部主扬声器与顶部听筒均清晰发出纯净 `440 Hz` 测试音，无爆音/无电流杂音、`IRQ1_STATUS` 0 过流/过温故障，停止后功放 cleanly 进入低功耗态。 |
| **`A3`** | **iOS 16 `mediaserverd` + `VirtualAudio.plugin` 完整系统播放（外放 + 听筒 + 音量键）**：<br>1. `A3a` 探测首选路线 `IOAudio2Device`（否则切薄层 `AudioServerPlugIn` → `IOQcomAudioUserClient`），完整发布 `"Speaker"` + 强制 **`"Hawking"`** + `"Codec"`（含 element 3 听筒静音控制）+ `"Actuator"`（直连 `V2` `DW7800`）。<br>2. 在实机重新启用 `/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin`，核验 19.2 MHz vs 24 MHz CoreAudio 时钟与 `EngineStatus` 时间戳同步（消除欠载/漂移）。<br>3. 联动实体音量键、控制中心音量滑条、系统锁屏/打字音、Safari 视频播放与听筒/外放切换。 | 1. `IOQcomAudioRing.h`（无锁/单锁环形缓冲、时钟时间戳换算、欠载静音填零）通过 ASan/UBSan + `>= 12` 变异全杀。<br>2. **实机验收**：`mediaserverd` 0 崩溃，控制中心音量条生效、Safari 播放音视频音画同步流畅无破音、锁屏/通知音正常、同时 `V2` 触感反馈工作正常。 |
| **`A4`** | **SLIMbus + `WCD934x`（Tavil）编解码器 + 模拟麦克风录音闭环**：<br>1. 新增标准 C++ ADT 驱动 `IOQcomSLIMbus`（`slim_aud 0x171c0000` / BAM `0x17184000` / SPI 163,164 / `gpio149..152`）与 `IOQcomWCD934x`（reset `gpio143`、IRQ `gpio123`、RPMh `"lnbclka2"` 9.6 MHz + `bobc1` 3.312 V、AMIC1/3/4 偏置与 ADC/DEC 路由）。<br>2. 打通 ADSP `SLIMBUS_0_TX (0x4001)` + `ADM` + `ASM_STREAM_CMD_OPEN_READ_V3` 录音管线，接通 `"Codec"` 输入流（`'dsrc' = 'imic'`），并恢复 `SubServerConfiguration.plist` `StartRecorderServer = True`。 | 1. SLIMbus NGD 帧编解码与 WCD934x 寄存器表通过 ASan/UBSan + `>= 12` 变异全杀。<br>2. **实机验收**：iOS 语音备忘录（Voice Memos）清晰录制人声并经扬声器回放，无直流偏移/啸叫/丢帧。 |
| **`A5`** | **VoLTE / 蜂窝双向通话语音媒体通路（与 `B6` 合拢！）**：<br>1. `A5a` 实机探测 SM8150 MPSS 在中国电信 `460-11` VoLTE 呼通后实际走的媒体路径：<br>   - **首选路径 A（硬件 Modem↔ADSP CVD）**：在 `IOQcomAPR` 启用 `MVM (0x09)` / `CVS (0x0A)` / `CVP (0x0B)` + 128 KiB 共享 mailbox（`0x0001333B`）+ VSID `0x10C02000`，将 `SEC_MI2S_RX`（听筒/外放）与 `SLIMBUS_0_TX`（主麦/降噪副麦）直接绑定至 Hexagon 语音 DSP（最低延迟与最低功耗）；<br>   - **备选路径 B（AP 侧 IMSRTP）**：若 `CommCenter` 在 `IMSRTP (0x28)` 走 AP 终止 RTP，则在独立模块桥接 `pdp_ip1` UDP RTP（AMR-WB/AMR-NB/PCMU）至 `IOQcomAudio`。 <br>2. 对接 `"Baseband Voice"` 与 `IOQcomBasebandIms.h`（淘汰 `AUDIO 0xe1` 占位 stub），实现通话中**听筒 ↔ 免提外放**（经 `"Codec"` element 3 静音控制联动双 `CS35L41`）与**静音开关**实时切换。 | 1. CVD / IMSRTP 纯逻辑状态机通过 ASan/UBSan + `>= 12` 变异全杀。<br>2. **实机验收**：中国电信 `460-11` 双向 VoLTE 呼出/来电均实现**双方清晰听见人声**，通话中切换听筒/免提与静音正常，挂断后干净释放语音会话且不干扰媒体播放与 C4 休眠。 |
| **`A6`** | **低功耗 PM 收口 + 3.5 mm 耳机/Hi-Fi DAC（可选扩展）+ 独立子代理最终全架构审计**：<br>1. **电源与热回归**：空闲超时（如播放停止 2 s 后）自动关闭 `ASM/ADM/AFE`、`CS35L41` 进低功耗待机、撤销 `WCD934x` `lnbclka2`/`bobc1` 投票与 `qupv3_0` GCC 时钟；用 `tools/sweet-power-check.py` 实测音乐播放停止后息屏 C4 恢复至 **`>= 95%`** 且无温升回退。<br>2. **3.5 mm 耳机 / `ES9218P`（可选）**：接入 `WCD934x` MBHC 插拔检测与 `IOQcomES9218P`（低功耗旁路模式打通 3.5 mm 耳机+耳麦，进阶可开放 `TERT_MI2S_RX` Hi-Fi Quad DAC）。<br>3. **强制独立子代理架构审查（Mandatory Final Audit）**：启动全新独立 `research` 子代理，严格对照第 5 节验收标准逐文件审查全部新增/修改驱动，所有中/高风险问题清零后方可签收完结。 | 1. `sweet-power-check.py` 息屏 15 s 静默窗口验证 C4、温度、`dGSI`、`LUN 4/5 writes=0` 全部零回退。<br>2. 独立子代理审查报告 0 高危 / 0 中危遗留，全部建议收口并通过回归测试。 |

---

## 5. 强制驱动标准化与验收标准（对标 `B7` 基线）

本计划中所有新增与扩展驱动（`IOQcomDW7800`、`IOQcomAPR`、`IOQcomCS35L41`、`IOQcomSLIMbus`、`IOQcomWCD934x`、`IOQcomES9218P`、`IOQcomAudio`、`IOQcomQupClock` 扩展）**必须自始至终严格满足以下全部硬指标**（不接受“先凑合跑通再重构”）：

1. **标准 C++ ADT `IOService` 与对称生命周期**
   - 全部通过 `KernelConfigTables.cpp` `IONameMatch` 从 ADT 匹配挂载，**严禁**在 `bsd_init.c` 或其他驱动的 `start()` 中手工 `new`/`ensurePublished()`。
   - 严格 ADT 数据驱动（`reg`/IRQ/GPIO/I2C 地址/SMMU SID/时钟 ID 全部从 ADT 读取，禁止散落魔数硬编码）。
   - 对称 `start()` / `stop()` / `free()`：任意中段失败必须完整回滚已分配内存、已撤销时钟/RPMh 票据、已解绑中断与子服务，支持多次干净卸载/重启。
2. **`IOWorkLoop` 事件驱动 + 零无故阻塞（Zero Blocking / Zero Polling）**
   - 全部中断、定时与异步回调统一走 `IOWorkLoop` + `IOCommandGate` + `IOFilterInterruptEventSource` / `IOTimerEventSource`。
   - **绝对禁止**在驱动主路径、锁内或等待硬件/IPC 响应时使用 `IOSleep()`、`delay()` 盲等或隐藏循环轮询；`setTimeoutMS()` 等可能重入 `IOWorkLoop` 的操作必须在释放自有互斥锁后调用，杜绝 AB-BA 锁序反转。
   - 严禁在中断禁用上下文调用 `IOLog` / 分配内存 / 获取睡眠锁。
3. **标准 2 态 IOKit 电源管理（`IOPMPowerState`）与空闲低功耗门控**
   - 每个物理硬件驱动均接入 `PMinit()` / `joinPMtree()` / `registerPowerDriver()` / `setPowerState()` / `PMstop()`，响应息屏与系统休眠。
   - 无音频流/无震动时自动释放功放 Boost、AFE/SLIMbus、RPMh `lnbclka2`/`bobc1` 及 QUPv3 时钟，**实机以 `tools/sweet-power-check.py` 验收息屏 C4 驻留与电池温度零回退**。
4. **单写者与内存/栈安全**
   - 时钟、RPMh、TLMM GPIO、SMMU、GLINK 严格走既有单写者服务接口，严禁跨驱动直写共享 MMIO 页。
   - 内核栈严禁出现 `>= 256 B` 局部数组；每条 `SWEET` 日志 `<= 254 B`。
   - 硬件安全护栏不可绕过（`DW7800` LDO `<= 2.8 V` + 超时急停、`CS35L41` 保守听筒增益上限 + 过温/过流中断保护、`LUN 4/5 writes=0`、`ldoc10` 禁碰）。
5. **纯逻辑协议解耦 + 宿主机 ASan/UBSan + 变异测试**
   - 每个阶段均须抽出无 IOKit 依赖的纯逻辑头文件（寄存器/协议编解码、状态机、重采样/环形队列），在 `tools/tests/` 新增对应测试套件：编译开启 `-fsanitize=address,undefined`，并通过 **`>= 10` 个针对性变异用例 100% 击杀**。
6. **强制独立子代理最终架构复审（Mandatory Independent Subagent Review）**
   - 在 **Track V（`V2` 后）** 与 **Track A（`A6` 后）** 收官前，必须启动一个**全新独立的 `research` 子代理**对全部驱动代码执行架构与并发审查（重点检查：标准 IOKit 匹配与对称销毁、潜在阻塞/轮询、锁序与中断安全、PM 状态机泄漏、电源回归风险、硬件安全上限）。唯有审查发现的隐患全部修补并二次实机验收后，阶段方可标记闭环。
