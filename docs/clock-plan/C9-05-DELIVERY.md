# C9-05 交付结论：MH2LM 时钟与显示电源子系统能力清单与边界

[返回 C9](09-coverage.md) · [逐资源覆盖表](C9-01-COVERAGE.md) · [当前状态](../STATUS.md)

- **日期**：2026-12-08
- **目标设备**：LG G8X ThinQ（`mh2lm` / Qualcomm SM8150），iOS 16.7.16 XNU（`full-source`）
- **ADT 基线**：`0194` `ADT_DISPCC`（`25,160 B`，`sha256=25601842...`，`L1-1`～`L1-4` 零 ADT 改动）
- **实机证据基线**：`0122`～`0203`（逐卡实机日志环经 `audit-clock-log.py` 全链审计 `rc=0`；`0203` 已实机闭环 `C9-04` 唯一生产路径回归，连续 3/3 轮息屏真断电与冷上电重建全绿）

> **纪律声明（C9-05）**：本清单严格区分**实机已验能力**、**仅宿主机（host-only）故障覆盖**、**继承保护不接管项**与**未实现／未验证项**；不以控制器 Ready 替代未实现能力，不越界宣称整机 CPU/CX 睡眠。

---

## 一、本轮已实机闭环的时钟与电源能力清单

### 1.1 公共时钟服务与控制平面（`C1`）
- **`IOQcomClockProvider`**：公共 `IOQcomClockHandle` / `IOQcomClockPllHandle` / `IOQcomClockDomainHandle` 生命周期、引用计数、锁顺序、父先子后与 `SweetClockLeaseDoor` 多消费者租约门（4 组真实消费者绑定：`SweetMDSS-Core`、`SweetMDSS-RSC`、`SweetMDSS-DSI0`、`SweetMDSS-MDP`）。
- **实机锚点**：`0122`～`0202`。

### 1.2 `GCC`（`IOQcomGCC` / `cc1` — `C2` 8/8）
- **只读保护显示前置**：`gcc_disp_ahb_clk`（`cc1:0x1`, `0x10b00c`）、`gcc_disp_hf_axi_clk`（`cc1:0x2`, `0x10b038`）、`gcc_disp_xo_clk`（`cc1:0x3`, `0x10b048`）——实时只读校验与解码，零写（`0126`～`0202`）。
- **已验写入样本（opt-in 诊断树，默认产品树零写）**：
  - `gcc_pdm_xo4_clk`（`cc1:0x4`）：Branch 开关与共享引用（`0130`～`0133`）
  - `gcc_pdm2_clk_src`（`cc1:0x5`）：RCG 整分频升降频（`19.2↔9.6 MHz`）、父扫描、分数 `mnd=0` 拒绝、仲裁及 `CX` corner 联动（`0172`～`0179`；注：`ROOT_OFF`，证编码／仲裁／联动，不证运行频率）
  - `gcc_xo_div4_clk`（`cc1:0x7`）＋`debugcc`（`0x162000`）：测频基准启停＋写前保存与写后还原（`0129`/`0131`）
  - `gcc_npu_axi_clk`（`BRANCH_VOTED` 单票来回，`0138`）与 `gcc_npu_bcr`（BCR 复位落点／脉宽／复原，`0139`）

### 1.3 `DISPCC`（`IOQcomDispCC` / `cc2` — `C6` + `C5` + `L1-1..L1-3`）
- **单写者不变量**：`IOQcomDispCC::writeRegister()` 为 DISPCC 已迁移资源的唯一物理写入口（`IOQcomDispCC.cpp` `writeRegister(`=10、`*(volatile uint32_t *)`=1、`kIOQcomGdscOnMask`=5、`kIOQcomDomainCapPowerOn`=1、`kIOQcomDomainCapPowerOff`=1）。
- **`MDSS Core GDSC`（`cc2:0x3`, `0x3000`, `caps=0x301`）**：
  - `C5-01` / `C6-07` 暖持票（`0169`/`0184`）
  - **`C5-03` 真塌缩**：息屏静默后实机塌缩至 `PWR_ON=0`（`0xf822f000 → 0xf822f001 → 0x7022f001`，静置落至完全断电 `0x22f001`，`stores=1, polls=1`；`0202` 连续 3/3 轮）
  - **`C5-02` 真冷上电**：亮屏逆序真冷上电（`0x22f001 → 0x22f000 → 0xf822f000`, `detail=cold-transition`, `stores=1, polls=2`；`0202` 连续 3/3 轮）
  - **`C8-07` 硬件 POR 观测与冷重建**：实机观测断电后 `MDP_TOP DISP_INTF_SEL (0xae01004)` 真实掉回 `0x100 → 0`、`CTL0_TOP (0xae02014)` 真实掉回 `0x20000 → 0x1f00`，亮屏重跑 Display RSC v2 init（57 项）＋补写 `DISP_INTF_SEL (1<<8)`＋完整 mode7 管线冷重建并正常刷新出图（`0202` 连续 3/3 轮）
- **`disp_cc_pll1`（`cc2:0x4`, `0x1000`, `600 MHz`, `caps=0x301`）**：
  - `C6-08` 启动 15 写锁相 600 MHz（`0181`～`0202`）
  - **`C5-08` 受控停转入已配置 STANDBY**：先切 `AHB RCG → XO 19.2 MHz`、核查 4 候选 RCG 零选中，3-store 停入 `0x800004`（`op=0x1→0, usr=0x7→0, polls=1`；`0198`/`0201`/`0202`）
  - **`C5-07` 从 STANDBY 3-store 重启锁相 600 MHz**（`0x800004 → 0xd0800005, polls=2`；`0198`/`0201`/`0202`）
- **`disp_cc_pll0`（`0x0000`, `1380 MHz`）**：只读观测与锁相校验（`0190`～`0202`）；写路径故意禁用。
- **核心 RCG**：
  - `disp_cc_mdss_ahb_clk_src`（`cc2:0x6`, `0x22bc/0x22c0`）：实机双向切换 `75 MHz (PLL1)` ↔ `19.2 MHz (XO)`（`0183`～`0202`）
  - `disp_cc_mdss_mdp_clk_src`（`cc2:0x2`, `0x20c8/0x20cc`）：实机双向切换 `460 MHz (PLL0)` ↔ `19.2 MHz (XO)`（`0190`/`0201`/`0202`）
- **全部 10/10 显示 Branch（`branch=0..9`）**：
  - `branch=3..6`（`esc0`/`byte0`/`byte0_intf`/`pclk0`）：息屏关 / 亮屏开实机闭环（`0185`～`0202`）
  - `branch=0/1/2/7/8/9`（`ahb`/`mdp`/`vsync`/`non_gdsc_ahb (BRANCH_VOTED)`/`rscc_ahb`/`rscc_vsync`）：息屏依叶到根全停 / 亮屏逆序全开实机闭环（`0201`/`0202`）

### 1.4 `RSC` 通道与 `RPMh` 资源客户端（`C3` 8/8 + `C4` 9/9 + `C6-11..14`）
- **`IOQcomRSCChannel(apps)`**（`DRV2`, `0x18220000`, `INTID 37`）：ACTIVE 唯一物理写者与中断拥有者（`0140`～`0202`）。
- **`IOQcomRSCChannel(display)`**（`DRV0`, `0x0af20000`, `INTID 161`）：display RSC/TCS/wrapper 唯一物理写者与 `INTID 161` 唯一拥有者；`C9-04` 已彻底删除 `SweetMDSS` 的退役直写与旧 IRQ 兼容路径并经 `0203` 实机 3/3 轮回归闭环（`0192`～`0203`）。
- **`IOQcomRPMhCC`（`cc3:0x1/0x2`, `xo.lvl`/`xo.lvl.ao`）**：ACTIVE 投票、别名聚合、confirmed 去重、epoch 失效（`0158`～`0164`）。
- **`IOQcomRPMhVRM`（`ldoc3`）**：共享 rail 保护（末票按 `lastDisableRequiresHandoff` 拒绝，`0165`～`0202`）。
- **`IOQcomRPMhARC`（`cx.lvl`/`mx.lvl`/`mmcx.lvl`）**：5 段升票至 Turbo（`64/384/384`）＋真实息屏两段降档（`mmcx 6→2`, `mx 6→2`, `64/128/64` 保留同行 `LOW_SVS`）＋亮屏逆序升回 Turbo（`0166`～`0202`）。
- **`IOQcomRPMhBCM`（`CN0`）**：`300 MB/s` ↔ `0`（`0x40000000`）真机息屏归零与亮屏恢复、`no-write` 去重（`0168`/`0201`/`0202`）。
- **`IOQcomDispBCM`（`[MM1, MM0]`, `vcd=4`）**：原子双成员 VCD 组四态闭环（抬票 / `no-write` / 归零 / 重取）；`C9-04` 已删除 `SweetMDSSNoC.inc` 的退役双账本回退分支并经 `0203` 实机回归闭环（`0195`～`0203`）。

---

## 二、单写者与保留未迁移代码边界（`C9-04` 核对）

| 模块 / 文件 | 已迁移区域直写计数 | 保留的未迁移路径（明确边界） |
|---|---|---|
| `SweetMDSSCore.inc` | `dp_wr(` = **0** | 无（全迁 `IOQcomDispCC`） |
| `SweetMDSSClock.inc` | `dp_wr(` = **0** | 无（全部 10 支 branch 全迁 `IOQcomDispCC`） |
| `SweetMDSSNoC.inc` | `dp_wr(` = **0**，`dp_wr64(` = **0** | 仅保留未迁单成员 display BCM（`MC0`/`SH0`/`ACV`）语义编码，所有物理写均经 `IOQcomRSCChannel`；退役的非委派直写 RSC/GIC 路径与 `[MM1, MM0]` 旧账本已于 `C9-04` 删除 |
| `SweetDispRscDoor.{h,cpp}` | `*(volatile uint32_t *)` = **0** | 已于 `C9-04` 删除 `sweet_disp_rsc_irq_claim_legacy`/`release_legacy`，`INTID 161` 仅归 `IOQcomRSCChannel` |
| `SweetMDSSLink.inc` | — | **明确保留未迁**：DSI0 link RCG/div/misc（`0x8000`/`0x2110`/`0x2098`/`0x2128`），与 `IOQcomDispCC` 零重叠 |
| `SweetRPMh.cpp` | — | **明确保留未迁**：`ldoa5`/`ldoa14`/`ldoa17` VRM 兼容路径，以及旧 `!fDelegated` 兼容分支（默认真机树均走 `executor=channel`；后续若需清除另立 `C9-04/apps-rsc-direct`） |

---

## 三、Host-Only 故障覆盖（仅宿主机 ASan/UBSan + 变异测试，真机不人为注入）

以下负向／故障边界已由 31 套 ASan/UBSan 宿主机测试与变异测试全绿覆盖，未在真机主动破坏硬件状态：
- 任意单写者门（Branch / PLL / RCG / Domain / ClockLease / DispRSC / AppsRSC）撤回时的 fail-closed 零回退拒绝；
- 缺少或非法 `sweet,display-noc-delegated`、只读 display channel、非独占 `[MM1, MM0]` VCD 的零写拒绝；
- `GDSC` 塌缩/上电（`HW_CONTROL`、`SW_OVERRIDE`、已有使用者、PLL1/RCG/branch 未静默、`PWR_ON` 超时）、`PLL1` 停转（4 候选 RCG 有子用户、`!LOCK_DET` 超时锁存 `uncertain`）、`RCG` `CMD_UPDATE` 超时与分频越界；
- 伪造／过期／已撤回时钟租约访问 display RSC 的零 MMIO 拦截；
- GDSC 断电期对 `0xae00000` / `0xaf20000` 的总线访问陷阱（`0` 命中）。

---

## 四、明确未覆盖、继承保护与 PM 深度声明

1. **继承保护对象（故意不接管，不运行 `disable-unused`）**：
   - `GCC_DISP_AHB` / `GCC_DISP_HF_AXI` / `GCC_DISP_XO`（只读保护）；
   - `UFS` / `USB` 的 GCC 时钟与 GDSC（未映射入 `IOQcomGCC`）；
   - `ldoc3` / `ldoa5`（与 UFS/USB PHY 共享，禁止撤末票）；
   - `disp_cc_pll0`（1380 MHz，只读核验，写路径禁用）。
2. **当前已验证的 PM 深度**：
   - **仅限于 Layer-1 显示子系统真实息屏断电与冷重建**（面板下电 → DSI PHY 休眠 → `CN0`/`[MM1,MM0]`/`MC0`/`SH0`/`ACV` 归零 → 10/10 显示 branch 全停 + `MDP/AHB RCG → XO` + `disp_cc_pll1` STANDBY → `MDSS Core GDSC (0x3000)` 真塌缩 `PWR_ON=0` → display `ARC` 降档至 `64/128/64`；亮屏严格逆序升 ARC → 真冷上电 → 恢复核心时钟/PLL1/RCG/RSC/CN0 → 硬件 POR 重建与亮屏出图）。
   - **Display RSC（`0xaf20000`）**：真机 `0202` 实证位于非 GDSC 电源岛（`override=0x120`, `pdc0=0x4520` 在 `MDSS Core GDSC` 塌缩后保留），故尚未发生 Display RSC 自身物理掉电丢失。
3. **本轮未实现／未验证（明确不宣称可用）**：
   - **`C5-09`**：运行中 PLL 动态改频（返回 `Unsupported`）；
   - **`C7`**：`VIDEOCC`、`CAMCC`、`GPUCC`、`NPUCC`（无近期消费者，暂缓）；`SCC`（LG DTB `disabled`，本机不适用）；
   - **`C8-01`～`C8-06`**：RPMh `SLEEP`/`WAKE` TCS 编程与整机 CPU/CX 睡眠；
   - **`C8-08`～`C8-09`**：RSC 通道物理失电重建与客户端需求重放；
   - **第二层外围低功耗**：息屏期间 USB / 触控 / UFS / 后台活动止血。
