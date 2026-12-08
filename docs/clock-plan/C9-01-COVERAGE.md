# C9-01 结果：逐资源能力覆盖表与第一层真实息屏作战清单

[返回 C9](09-coverage.md) · [返回总计划](../CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md)

- **日期**：2026-12-08
- **代码基线**：`/home/shenli/work1/ref/ios-mh2lm` `full-source`（已含 `C0–C6`、`L1-1 / C5-08` `0198`、`L1-2` `0201`、`L1-3 / C5-03 / C5-02 / C8-07` `0202` 实机闭环，以及 `L1-4 / C9-04 + C9-05` 收口）
- **验收等级**：**逐资源对账与实机闭环完成（`0122`～`0203` 实机闭环，正式交付见 [C9-05 交付结论](C9-05-DELIVERY.md)）**
- **前置来源**：[C0-02 所有权表](C0-02-OWNERSHIP.md)、[C0-04 需求清单](C0-04-DEMAND.md)、[C0-05 控制器范围](C0-05-SCOPE.md)、[C2](02-gcc.md)、[C3](03-rsc.md)、[C4](04-rpmh-clients.md)、[C5](05-rate-and-power.md)、[C6](06-display.md)、[STATUS](../STATUS.md)

> **纪律说明**：本表按单资源／单能力粒度登记，**不以控制器“Ready”代替未实现能力**；源码存在但真机未执行过写转换的能力，显式标为「本地已验／真机未触发」或「受阻」，严禁写成实机通过。

---

## 一、逐资源能力覆盖总表

能力列约定：`Q`=QueryConfig/State、`E`=Enable/PowerOn/Start、`D`=Disable/PowerOff/Stop、`R`=SetRate/RCG、`Rst`=Reset、`Res`=Cold Restore/Rebuild。符号含义：
- **实机** = 已有真实 LG G8X 日志环证据；
- **本地** = 仅宿主测试／变异覆盖，真机未实际触发写转换；
- **只读** = 仅查询／门控检查，禁止写；
- **拒绝(实机)** = 真机实测按名拒绝（如 `users-present`、`mnd-width-zero`、`domain-absent`）；
- **—** = 未实现／不支持（调用返回 `Unsupported`/`NotReady`）。

### 1.1 GCC（`cc1`，`IOQcomGCC`，4 个常驻页＋1 个可选 NPU 探测页）

| 资源 ID | 资源名与寄存器（物理／偏移） | 类型 | 使用者 | 父源 | Domain / Corner | Q | E | D | R | Rst | Res | `caps` 掩码 | 原 writer → 现 owner | 证据等级与实机锚点 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| `cc1:0x1` | `gcc_disp_ahb_clk`（`0x10b00c`，`pinned=1`） | Branch (`HALT_DELAY`) | DISPCC / MDSS 访问前置（保护） | 继承（未知父） | 无（0） | 实机 | — | — | — | — | — | `0x3` | ABL 继承 → `IOQcomGCC`（只读） | **实机通过（只读）**：`0126–0196`（`raw=0x80000003`，每轮 C5/C6 门实时重读） |
| `cc1:0x2` | `gcc_disp_hf_axi_clk`（`0x10b038`） | Branch (`HALT_CHECK`) | MDSS AXI 数据路径（保护） | 继承（未知父） | 无（0） | 实机 | — | — | — | — | — | `0x3` | ABL 继承 → `IOQcomGCC`（只读） | **实机通过（只读）**：`0126–0196`（只读快照与解码，零写） |
| `cc1:0x3` | `gcc_disp_xo_clk`（`0x10b048`，`pinned=1`） | Branch (`HALT_DELAY`) | DISPCC XO 参考（保护） | `BI_TCXO` (19.2 MHz) | 无（0） | 实机 | — | — | — | — | — | `0x3` | ABL 继承 → `IOQcomGCC`（只读） | **实机通过（只读）**：`0126–0196` |
| `cc1:0x4` | `gcc_pdm_xo4_clk`（`0x133008`） | Branch (`HALT_CHECK`) | C2-03/04/05 诊断样本（无消费外设） | `BI_TCXO` (19.2 MHz) | 无（0） | 实机 | 实机* | 实机* | — | — | — | `0x3`（门控需 opt-in 树） | 无 → `IOQcomGCC` | **实机通过**：`0130/0131`（C2-03）、`0132`（C2-04 关/开）、`0133`（C2-05 共享引用）；默认产品树零写 |
| `cc1:0x5` | `gcc_pdm2_clk_src`（`0x133010`/`0x133014`，`mnd=0`） | RCG (`HALT_DELAY`) | C2-02 / C5-04/05/06/10/11/12 诊断样本 | `XO` / `GPLL0_MAIN` / `GPLL0_EVEN` | `CX` (`9.6/19.2/60 MHz`) | 实机 | — | — | 实机（整分频） / 拒绝(分数) | — | — | `0x403` | 无 → `IOQcomGCC` | **实机通过**：`0172`（C5-04 19.2↔9.6）、`0173`（C5-05 父扫描）、`0174`（C5-06 分数拒绝）、`0176`（C5-10 仲裁）、`0178/0179`（C5-11/12 corner 联动）；**注**：root 为 `ROOT_OFF`，仅证编码与仲裁、不证运行频率 |
| `cc1:0x6` | `gcc_pdm2_clk`（`0x13300c`） | Branch (`HALT_CHECK`) | C2-02 只读诊断 | `cc1:0x5` | 无（0） | 实机 | — | — | — | — | — | `0x3` | 无 → `IOQcomGCC` | **实机通过（只读）**：`0126–0196` |
| `cc1:0x7` | `gcc_xo_div4_clk`（`0x143008`） | Branch (`HALT_CHECK`) | C2-08 debugcc 测量参考基准 | `XO/4` (4.8 MHz) | 无（0） | 实机 | 实机* | 实机* | — | — | — | `0x3`（测量 opt-in） | 无 → `IOQcomGCC` | **实机通过**：`0129/0131`（C2-08 测频基准启停＋还原） |
| `debugcc` | `0x162000/04/08/38/3c` | Debug Mux + 计数器 | 验收测频基础设施 | `cc1:0x7` | 无（0） | 实机* | 实机* | 实机* | — | — | — | opt-in 树 | 无 → `IOQcomGCC` | **实机通过**：`0129/0131`（C2-08，写前保存＋写后验证还原） |
| `S4` (opt-in) | `gcc_npu_axi_clk`（`0x14d008`） | `BRANCH_VOTED` | C2-06 样本（无消费外设） | 继承 | 无（0） | 实机* | 实机* | 实机* | — | — | — | opt-in 树 | 无 → `IOQcomGCC` | **实机通过（单票来回）**：`0138`（C2-06，聚合 OFF 未覆盖） |
| `S5` (opt-in) | `gcc_npu_bcr`（reset id 3） | Reset (BCR) | C2-07 样本（无消费外设） | — | 无（0） | 实机* | — | — | — | 实机* | — | opt-in 树 | 无 → `IOQcomGCC` | **实机通过（落点/脉宽/复原）**：`0139`（C2-07，无硬件复位代理） |
| UFS / USB GCC | UFS / USB branch & GDSC（未映射入 `IOQcomGCC`） | 保护对象 | `sweet_ufs` / `sweet_usb` | ABL 继承 | ABL 继承 | 只读（`sweet_usb.c`） | — | — | — | — | — | 未登记 | ABL 继承（XNU 无 writer） | **未实机覆盖（故意保护不接管）**：按 C0-04 保护，不运行 `disable-unused` |

### 1.2 DISPCC（`cc2`，`IOQcomDispCC`，`0x0af00000 / 0x20000`）

> `IOQcomDispCC` 公开时钟列表保持 C6-01/02 的 2 项（`cc2:0x1`, `cc2:0x2`），其余已迁移资源经 4 扇单 owner 交接门（`SweetDispBranchDoor` / `SweetDispPllDoor` / `SweetDispRcgDoor` / `SweetDispDomainDoor`）及 `IOQcomClockProvider` 公共句柄组（`SweetClockLeaseDoor`）暴露，全文件唯一写辅助为 `IOQcomDispCC::writeRegister()`。

| 资源 ID | 资源名与偏移 | 类型 | 使用者 | 父源 | Domain / Corner | Q | E | D | R | Rst | Res | 能力 / 模式 | 原 writer → 现 owner | 证据等级与实机锚点 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| `cc2:0x3` | `MDSS Core GDSC`（`0x3000`） | Local GDSC | `SweetMDSS-Core` (`binding=1`) | 访问：`cc1:0x1` | `CX` (`vdd_mm`) | 实机 | **实机（`0202` 真冷上电）** | **实机（`0202` 真塌缩）** | — | — | **实机（`0202` 冷重建）** | `caps=0x301`；handoff `warm-hold` + `collapse/power-on` | `SweetMDSSCore.inc` → `IOQcomDispCC`（`dp_wr=0`） | **已全闭环**：C5-01(0169) / C6-07(0184) 暖持票 + **`0202`（L1-3）3/3 轮实机闭环 `C5-03` 真塌缩（`0xf822f000→0x7022f001→0x22f001`, `PWR_ON=0`）与 `C5-02` 真冷上电（`0x22f001→0xf822f000`, `cold-transition`, `polls=2`）** |
| `cc2:0x4` | `disp_cc_pll1`（`0x1000`，600 MHz） | Trion PLL | `SweetMDSS-Core`（供 `AHB RCG`） | `BI_TCXO` (19.2 MHz) | `CX` (`vdd_mm`) | 实机 | **实机（C6-08 15 写 + `0198/0201/0202` C5-07 3-store STANDBY 重启）** | **实机（`0198/0201/0202` C5-08 3-store 停入 STANDBY）** | —（待 C5-09） | — | — | `caps=0x301`；handoff `600 MHz` + `stop/start` | `SweetMDSSCore.inc` → `IOQcomDispCC`（`dp_wr=0`） | **已闭环 `C6-08`/`C5-08`/`C5-07`**：`0198`(4/4)、`0201`(3/3)、`0202`(3/3) 实机完成 `0xd0800005↔0x800004` 停转与锁相重启 |
| `PLL0`（未分配独立公号） | `disp_cc_pll0`（`0x0000`，1380 MHz） | Trion PLL | `SweetMDSS-Core`（供 `MDP RCG`） | `BI_TCXO` (19.2 MHz) | `CX` (`vdd_mm`) | 实机 | —（写禁用） | — | — | — | — | handoff **只读**（`write-unverified`） | ABL 继承，`SweetMDSSCore.inc` 旧写已删 → `IOQcomDispCC`（只读） | **C6-09b(0190) / C6-10(0191–0202) 实机通过（只读验证 1380 MHz）**；写路径保持禁用（未来需停/重起 `PLL0` 时单开 `C6-08b`） |
| `cc2:0x6` | `disp_cc_mdss_ahb_clk_src`（`0x22bc`/`0x22c0`） | RCG (`mnd=0`) | `SweetMDSS-Core`（供 branch 0/7/8） | `sel=0` XO 19.2 MHz / `sel=4` PLL1 75 MHz | `CX` | 实机 | — | — | **实机（`75 MHz ↔ XO 19.2 MHz`）** | — | — | handoff RCG (`root=0`) | `SweetMDSSCore.inc` → `IOQcomDispCC`（`dp_wr=0`） | **C6-09(0183–0196) + `0198/0201/0202` 实机双向切换闭环**（`0x40f ↔ 0x0`, `CMD 0x10→0x11`） |
| `cc2:0x2` | `disp_cc_mdss_mdp_clk_src`（`0x20c8`/`0x20cc`） | RCG (`mnd=0`) | `SweetMDSS-Core`（供 `branch=1`） | `sel=0` XO 19.2 MHz / `sel=1` PLL0 460 MHz / (`4/5` 未知) | `CX` (`vdd_mm`) | 实机 | — | — | **实机（`460 MHz ↔ XO 19.2 MHz`）** | — | — | 列表 `caps=0x1`；handoff RCG (`root=1`) | `SweetMDSSCore.inc` → `IOQcomDispCC`（`dp_wr=0`） | **C6-09b(0190) + `0201/0202` 实机双向切换闭环**（`460 MHz ↔ 19.2 MHz`） |
| `cc2:0x7` | `disp_cc_mdss_ahb_clk`（`branch=0`, `0x2080`） | Branch (`HALT`) | Core / RSC / DSI0 / MDP | `cc2:0x6` (AHB RCG) | 无（访问受 `cc1:0x1`） | 实机 | **实机（`0201/0202`）** | **实机（`0201/0202`）** | — | — | — | handoff + 公共句柄 | `SweetMDSS` → `IOQcomDispCC`（`dp_wr=0`） | **C6-03b/04/05/06/10 + `0201/0202`（L1-2/L1-3）实机全闭环**：真机关断与唤醒开启均已验证 |
| `cc2:0x1` | `disp_cc_mdss_mdp_clk`（`branch=1`, `0x200c`） | Branch (`HALT`) | Core / DSI0 / MDP | `cc2:0x2` (MDP RCG) | 无 | 实机 | **实机（`0201/0202`）** | **实机（`0201/0202`）** | — | — | — | 列表 `caps=0x1` + handoff + 公共句柄 | `SweetMDSS` → `IOQcomDispCC`（`dp_wr=0`） | **C6-02/03b/05/10 + `0201/0202`（L1-2/L1-3）实机全闭环**：真机关断与唤醒开启均已验证 |
| `cc2:0x8` | `disp_cc_mdss_vsync_clk`（`branch=2`, `0x2024`） | Branch (`HALT`) | DSI0 / MDP | `vsync_clk_src`（未迁） | 无 | 实机 | **实机（`0201/0202`）** | **实机（`0201/0202`）** | — | — | — | handoff + 公共句柄 | `SweetMDSS` → `IOQcomDispCC`（`dp_wr=0`） | **C6-03b/04/05 + `0201/0202`（L1-2/L1-3）实机全闭环**：真机关断与唤醒开启均已验证 |
| `cc2:0x9` | `disp_cc_mdss_esc0_clk`（`branch=3`, `0x2038`） | Branch (`HALT`) | DSI0 / Link ULPS | `esc0_clk_src`（未迁） | 无 | 实机 | 实机 | 实机 | — | — | — | handoff + 公共句柄 | `SweetMDSS` → `IOQcomDispCC`（`dp_wr=0`） | **C6-03b(0185) + C6-04(0186–0202) 实机通过**：息屏关/亮屏开零直写 |
| `cc2:0xa` | `disp_cc_mdss_byte0_clk`（`branch=4`, `0x2028`） | Branch (`HALT`) | DSI0 / Link PHY0 | `byte0_clk_src` (`0x2110`) | 无 | 实机 | 实机 | 实机 | — | — | — | handoff + 公共句柄 | `SweetMDSS` → `IOQcomDispCC`（`dp_wr=0`） | **C6-03b(0185–0202) 实机通过**：暖/冷重建及息屏/亮屏关开写零直写 |
| `cc2:0xb` | `disp_cc_mdss_byte0_intf_clk`（`branch=5`, `0x202c`） | Branch (`HALT`) | DSI0 / Link PHY0 | `0x2128` div (`/2`) | 无 | 实机 | 实机 | 实机 | — | — | — | handoff + 公共句柄 | `SweetMDSS` → `IOQcomDispCC`（`dp_wr=0`） | **C6-03b(0185–0202) 实机通过**：暖/冷重建及息屏/亮屏关开写零直写 |
| `cc2:0xc` | `disp_cc_mdss_pclk0_clk`（`branch=6`, `0x2004`） | Branch (`HALT`) | DSI0 / Link PHY0 | `pclk0_clk_src` (`0x2098`) | 无 | 实机 | 实机 | 实机 | — | — | — | handoff + 公共句柄 | `SweetMDSS` → `IOQcomDispCC`（`dp_wr=0`） | **C6-03b(0185–0202) 实机通过**：暖/冷重建及息屏/亮屏关开写零直写 |
| `cc2:0x5` | `disp_cc_mdss_non_gdsc_ahb_clk`（`branch=7`, `0x4004`） | `BRANCH_VOTED` | `SweetMDSS-RSC` (`binding=2`) | `cc2:0x6` (AHB RCG) | 非 GDSC（CX） | 实机 | 实机 | **实机（`0201/0202`）** | — | — | — | handoff (`voted`) + 公共句柄 | `SweetMDSSClock.inc` → `IOQcomDispCC`（`dp_wr=0`） | **C6-03/06 + `0201/0202`（L1-2/L1-3）实机全闭环**：启动开写＋息屏末位退票关闭与亮屏重开全验证 |
| `cc2:0xd` | `disp_cc_mdss_rscc_ahb_clk`（`branch=8`, `0x400c`） | Branch (`HALT`) | `SweetMDSS-RSC` | `cc2:0x6` (AHB RCG) | 非 GDSC | 实机 | **实机（`0201/0202`）** | **实机（`0201/0202`）** | — | — | — | handoff + 公共句柄 | `SweetMDSSClock.inc` → `IOQcomDispCC`（`dp_wr=0`） | **C6-03c/06 + `0201/0202`（L1-2/L1-3）实机全闭环**：真机关断与唤醒开启均已验证 |
| `cc2:0xe` | `disp_cc_mdss_rscc_vsync_clk`（`branch=9`, `0x4008`） | Branch (`HALT`) | `SweetMDSS-RSC` | `vsync_clk_src` | 非 GDSC | 实机 | **实机（`0201/0202`）** | **实机（`0201/0202`）** | — | — | — | handoff + 公共句柄 | `SweetMDSSClock.inc` → `IOQcomDispCC`（`dp_wr=0`） | **C6-03c/06 + `0201/0202`（L1-2/L1-3）实机全闭环**：真机关断与唤醒开启均已验证 |
| 未迁移（Link） | `byte0_clk_src` (`0x2110`)、`pclk0_clk_src` (`0x2098`)、`byte0_intf_div` (`0x2128`)、`DSI0 misc/reset` (`0x8000`) | Link RCG / Div / Misc | `SweetMDSSLink.inc` | DSI0 PHY PLL (`0x0ae94400`) | `CX` / MDSS | `SweetMDSS` | `SweetMDSS` | `SweetMDSS` | `SweetMDSS` | `SweetMDSS` (`0x8000`) | `SweetMDSS` (link rebuild) | 未进 `IOQcomDispCC` | **仍为 `SweetMDSSLink.inc` 唯一 writer**（9 处 `dp_wr`） | **C6 明确未迁范围**；随 `operation=2/3` 已实机验证，后续按需走 `C9-R`／`C9-T` |
| 未迁移（只读） | `RSCC_BCR` (`0x4000`)、未用孤儿 RCG (`0x22a4`/`0x20e0`) | Reset / RCG | 仅只读核验 | — | — | 只读 | — | — | — | — | — | 无写路径 | 无 writer（`SweetMDSS` 只读） | 仅只读检查，零写 |

### 1.3 RPMhCC（`cc3`，`IOQcomRPMhCC`）与 RSC 通道（`IOQcomRSCChannel`）

| 资源 ID | 资源名与地址 / DRV | 类型 | 使用者 | 父源 / 通道 | Domain / Corner | Q | E | D | R | Rst | Res | 能力 / 模式 | 原 writer → 现 owner | 证据等级与实机锚点 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| `cc3:0x1` | `xo.lvl`（CmdDB ARC） | RPMh ARC clock | C4 诊断样本（无消费外设） | apps RSC (`DRV2`) | `active\|wake\|sleep`（仅 ACTIVE 实机） | 实机 | 实机 | 实机 | 只读 (19.2 MHz) | — | — | `QueryRate\|Enable\|Disable` + 缓存/失效 | 无 → `IOQcomRPMhCC` → `IOQcomRSCChannel(apps)` | **实机通过**：`0158–0164`（C4-01～06 投票/撤票/别名聚合/confirmed 去重/epoch 失效） |
| `cc3:0x2` | `xo.lvl.ao`（同 `xo.lvl` CmdDB） | RPMh ARC alias | C4-04 别名诊断样本 | apps RSC (`DRV2`) | `active\|wake` | 实机 | 实机 | 实机 | 只读 (19.2 MHz) | — | — | 同上（共享票账本） | 无 → `IOQcomRPMhCC` → `IOQcomRSCChannel(apps)` | **实机通过**：`0162–0164`（C4-04/05/06） |
| `RSC(apps)` | `0x18220000` / TCS `0x18220d00` / `INTID 37` | `IOQcomRSCChannel` (`DRV2`) | `SweetRPMh` / VRM / ARC / CN0 / `IOQcomRPMhCC` | 独立通道（TCS `0..1` active） | `apps` | 实机 | 实机（ACTIVE） | 实机（ACTIVE） | — | — | —（待 C8-08） | ACTIVE 执行器已迁；**SLEEP/WAKE TCS 未接管** | `SweetRPMh` → `IOQcomRSCChannel(apps)` | **实机通过（C3 8/8）**：`0140–0154`, `0158–0196`；SLEEP/WAKE 属 `C8-01～06` |
| `RSC(disp)` | `0x0af20000` / TCS `0x0af21c00` / wrap `0x0af30000` / `INTID 161` | `IOQcomRSCChannel` (`DRV0`) | `SweetMDSSNoC` / `IOQcomDispBCM` | 租约前置：`SweetMDSS-RSC` (`cc2:0x5/7/d/e`) | 非 GDSC 电源岛（`0202` 实证） | 实机 | 实机（ACTIVE） | 实机（ACTIVE） | — | — | **实机（`0202` v2 init 重跑）** | 唯一物理写者（`C9-04` 已删旧直写路径） | `SweetMDSSNoC.inc` → `IOQcomRSCChannel(display)`（`dp_wr=0`） | **实机通过**：`0192–0202`；`0202` 实证 GDSC 断电后保留 `override=0x120 pdc0=0x4520` 并重跑 57 项 v2 init 通过；`C9-04` 已清除非委派旧路径 |

### 1.4 RPMh 资源客户端（VRM / ARC / BCM）

| 资源名 | CmdDB 地址 / 属性 | 类型 | 使用者 | 通道 | Q | E | D | R | Rst | Res | 原 writer → 现 owner | 当前息屏（`operation=2`）状态 | 证据等级与实机锚点 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| `ldoc3` (`SweetRailHost`) | `0x41e00/04/08` (`1.2V`, `21.8 mA`) | VRM Rail | `SweetMDSS`（**与 UFS/USB PHY 共享**） | apps RSC | 实机 | 实机 | **保护禁关（末票拒）** | — | — | — | `SweetRPMh` → `IOQcomRPMhVRM` (C4-07) | **保持开启**（`own-rails` bit2） | **实机通过**：`0165–0196`（C4-07，末位撤票按 `lastDisableRequiresHandoff` 拒绝） |
| `ldoa5` (`SweetRailPHY`) | VRM (`0.88V`, `36 mA`) | VRM Rail | `SweetMDSS`（**与 USB/UFS PHY 共享**） | apps RSC | 实机 | 实机 | **保护禁关（末票拒）** | — | — | — | `SweetRPMh` 兼容层（未迁 `IOQcomRPMhVRM`） | **保持开启**（`own-rails` bit3） | **实机通过（兼容路径）**：`0165–0196`；按需扩至 `IOQcomRPMhVRM` 可另立 `C9-R` |
| `ldoa14` / `ldoa17` | Panel `VDDI 1.8V` / `VPNL 3.0V` | VRM Rail | `SweetMDSS`（面板独占） | apps RSC | 实机 | 实机 | 实机（释放本方票） | — | — | 实机 | `SweetRPMh` 兼容层（未迁 `IOQcomRPMhVRM`） | **息屏已释放本方票**（`panel-released=0x3`） | **实机通过（兼容路径）**：`0186–0196`（`operation=2/3`；物理 rail-off 不作断言） |
| `cx.lvl` / `mx.lvl` / `mmcx.lvl` | `0x30000` (8) / `0x30010` (8) / `0x30080` (7) | ARC Corner 链 | `SweetMDSS` + `IOQcomRPMhCornerBridge` | apps RSC | 实机 | 实机 | **实机（`0202` 真实息屏降压）** | — | — | 实机 | `SweetRPMh` → `IOQcomRPMhARC` (C4-08) | **息屏已降档脱离 Turbo**（`mmcx 6→2`, `mx 6→2`, `64/128/64`） | **实机通过**：`0166–0202`（`0202` L1-3 3/3 轮息屏降档与亮屏升回 `64/384/384`） |
| `CN0` | `0x50048` (`vcd=5`, `u=20000`, `w=4`) | Apps BCM（配置带宽） | `SweetMDSS` (`fManagedConfigBandwidth`) | apps RSC | 实机 | 实机 | **实机（`0201/0202` 息屏归零）** | 实机 (`300 MB/s ↔ 0`) | — | 实机 | `SweetRPMh` → `IOQcomRPMhBCM` (C4-09) | **息屏已归零**（`0x40000000`） | **实机通过**：`0168–0202`（`0201/0202` L1-2/L1-3 3/3 轮息屏归零与亮屏恢复） |
| `[MM1, MM0]` | `0x50088` (`w=32`) + `0x50084` (`w=64`), `vcd=4` | Display BCM 原子组 | `SweetMDSS`（显示数据带宽） | display RSC | 实机 | 实机 | 实机（息屏归零） | 实机 | — | 实机 | `SweetMDSSNoC.inc` → `IOQcomDispBCM`（`C9-04` 已删旧账本） | **息屏已归零**（`0 / 0x40000000`） | **实机通过**：`0195–0202`（C6-14 全四态＋`C9-04` 唯一生产路径） |
| `MC0` / `SH0` / `ACV` | `vcd=0` / `vcd=1` / `vcd=11` (`0x8`) | Display BCM 单成员组 | `SweetMDSS`（显示数据带宽） | display RSC | 实机 | 实机 | 实机（息屏归零） | 实机 | — | 实机 | `SweetMDSSNoC.inc` 兼容层（未迁） | **息屏已归零** | **实机通过（兼容路径）**：`0194–0196`；后续按需单立 `C6-14` 同型实例卡 |

### 1.5 公共消费者句柄组与未启用控制器

- **已接入 `IOQcomClockProvider` + `SweetClockLeaseDoor` 的 4 组消费者**：
  1. `SweetMDSS-Core`（6 句柄：`cc2:0x3/0x4/0x6/0x2/0x7/0x1`，`mask=0x3f`）— C6-10（`0191–0196` 实机通过）
  2. `SweetMDSS-RSC`（4 句柄：`cc2:0x5/0x7/0xd/0xe`，`mask=0x381`）— C6-06（`0189–0196` 实机通过）
  3. `SweetMDSS-DSI0`（7 句柄：`cc2:0x7,0x1,0x8..0xc`，`mask=0x7f`）— C6-04（`0186–0196` 实机通过）
  4. `SweetMDSS-MDP`（7 句柄：`cc2:0x1,0x7,0x8..0xc`，`mask=0x7f`）— C6-05（`0187–0196` 实机通过）
  - **遗留本地占位票**：`fClockBootToken`（`token=1`, `mask=0x7f`，早于 `IOQcomClockProvider::start()` 的暖接管锚点）仍在 `SweetMDSSClock.inc` 中贯穿息屏保持持有。
- **暂缓／不适用控制器（与 [C0-04](C0-04-DEMAND.md) / [C0-05](C0-05-SCOPE.md) 一致，无变化）**：
  - `VIDEOCC` (`0xab00000`)、`CAMCC` (`0xad00000`)、`GPUCC` (`0x2c90000`)、`NPUCC` (`0x9910000`)：**暂缓（无近期消费者）**。
  - `SCC` (`0x2b10000`)：**本设备不适用**（LG DTB `disabled`）。
  - `CPUCC/OSM`：**不在时钟计划内**（属 CPU DVFS / 电源计划）。

---

## 二、源码直写与单写者一致性本地核对（C9-01 / C9-04 核对）

`C9-04` 清理后源码静态核对结果（2026-12-08 实跑 `test-mh2lm-c9-04-retire-disp-noc-legacy.py`）：

1. **`SweetMDSSCore.inc`**：`dp_wr(` 代码计数 = **0**；全部 GDSC/PLL1/AHB RCG/MDP RCG/branch 写已收归 `IOQcomDispCC::writeRegister()`，`PLL0` 写路径保持禁用。
2. **`SweetMDSSClock.inc`**：`dp_wr(` 代码计数 = **0**；全部 10 支显示 branch (`0..9`) 已收归 `IOQcomDispCC::writeRegister()`。
3. **`SweetMDSSNoC.inc`**：`dp_wr(` = **0**、`dp_wr64(` = **0**；**已于 `C9-04` 彻底删除退役的非委派直连 display RSC/GIC 路径（`fMaps[11/13..15]`、`noCLegacyIRQThunk`、`handleNoCIRQ`、`active-exec=module`、`sweet_disp_rsc_irq_claim_legacy`）以及退役的 `[MM1, MM0]` 旧双账本回退分支（`fDispBCMActive` 等）**；仅保留未迁单成员 display BCM（`MC0`/`SH0`/`ACV`）语义编码，全部物理写唯一经 `IOQcomRSCChannel`。
4. **`SweetMDSSLink.inc`**：保持未迁范围——`0x8000`（DSI0 misc/reset mask）、`0x2110`/`0x2098`（DSI0 byte0/pclk0 link RCG）与 `0x2128`（`byte0_intf` `/2` 分频器）；**零与 `IOQcomDispCC` 重叠的双 writer**。
5. **后续可选清理**：`SweetRPMh.cpp` 旧 `!fDelegated` 兼容分支与 `ldoa5`/`ldoa14`/`ldoa17` 兼容路径暂保留（默认树走 `executor=channel`；待后续单立 `C9-04/apps-rsc-direct` 或 `C9-R` 评估）。

---

## 三、第一层（真实息屏：显示核心下电与冷重建）精确作战清单

### 3.1 当前 `operation=2`（息屏）后的真实硬件状态盘点

在 `0195/0196` 实机 `operation=2`（`parked=1 data-parked=1 link-down=1 own-rails=0xc panel-released=0x3`）后：
- **已关闭／已归零**：面板 DCS Sleep/DisplayOff + Reset-Low + 面板供电 `ldoa14`/`ldoa17` 本方票撤回；DSI0 PHY/link 下电（`LinkDormant`）；`branch=3/4/5/6`（`esc0`/`byte0`/`byte0_intf`/`pclk0`）门控关闭；`SweetMDSS-MDP` 租约释放（`holders=0`）；`SweetMDSS-DSI0` 租约释放（`holders=0`）；显示数据带宽 `[MM1,MM0]/MC0/SH0/ACV` 归零。
- **仍常开（第一层要逐项安全下电并冷重建的精确清单）**：
  1. **`disp_cc_pll1` (`cc2:0x4`, `0x1000`, 600 MHz)** — 仅被 `disp_cc_mdss_ahb_clk_src` (`cc2:0x6`, `0x22bc/0x22c0`) 选中（`sel=4`）；
  2. **`disp_cc_mdss_ahb_clk_src` (`cc2:0x6`, `0x22bc/0x22c0`)** — 停在 `PLL1 75 MHz`（`0x40f`），尚未切回 `XO 19.2 MHz`（`sel=0`）；
  3. **`disp_cc_mdss_mdp_clk_src` (`cc2:0x2`, `0x20c8/0x20cc`)** — 停在 `PLL0 460 MHz`（`0x100105`），尚未切回 `XO 19.2 MHz`（`sel=0`）；
  4. **`fManagedConfigBandwidth` (`CN0` `300 MB/s`)** — 持续占用 `apps RSC` config floor，连带锁死 `fNoCClockToken` (`SweetMDSS-RSC` 4 支 `branch=0/7/8/9`) 无法释放；
  5. **`fClockBootToken` (`token=1`) + `fCoreCoordToken` + `branch=0/1/2` (`ahb`/`mdp`/`vsync`)** — 暖启动遗留占位与核心时钟在息屏期持续开启，导致 `MDSS Core GDSC` 永远有活跃使用者；
  6. **`MDSS Core GDSC` (`cc2:0x3`, `0x3000`)** — 从未塌缩（`col=0`, `0xf822f000`），导致 `C5-03` 无合法窗口、`C5-02` 永缺冷态样本；
  7. **`fManagedARC` (`cx.lvl`/`mx.lvl`/`mmcx.lvl` `SweetDisplayTurbo`)** — 在 GDSC 常开期间持续钉在高 corner，无法回落。
- **第一层明确保持不动（防破坏其他子系统）**：
  - `GCC_DISP_AHB (cc1:0x1)` / `GCC_DISP_HF_AXI (cc1:0x2)` / `GCC_DISP_XO (cc1:0x3)`（访问 DISPCC 必需且按 C0-04 保持继承保护）；
  - `ldoc3` / `ldoa5`（`own-rails=0xc`，与 UFS/USB PHY 共享，继续禁止撤末票）；
  - `disp_cc_pll0`（`0x0000`，ABL 继承 1380 MHz，当前只读未迁写；将 `MDP RCG` 切回 `XO` 即可与 `PLL0` 脱钩，不阻塞 GDSC 下电；若后续需连同 `PLL0` 停机，另开 `C6-08b` 独立迁写）。

### 3.2 第一层分卡推进顺序（每卡一件事、全走已有单写者 owner）

| 序号 | 对应卡片 | 具体动作（下电 → 亮屏恢复） | 依赖与护栏 | 本卡顺带闭环的时钟计划卡 |
|---|---|---|---|---|
| **L1-1** | **`C5-08`（已完成：`0198` 实机闭环）** | 为 `IOQcomDispCC` 增加 `disp_cc_pll1`（`cc2:0x4`, `0x1000`）受控停机能力（`caps=0x301`），息屏（`operation=2` 尾部）切 `AHB RCG` 至 `XO 19.2 MHz` → 核查 4 候选 RCG 零选中 `PLL1` → 3-store 停 `PLL1` 进入 STANDBY（`0xd0800005->0x800004`, `polls=1`）→ 亮屏（`operation=3` 首部）3-store 重启锁相 600 MHz（`polls=2`）并切回 `AHB 75 MHz` | 零触碰 `GDSC`/`PLL0`/`CN0`/`ARC`；`0198` 实机 4/4 完整循环、`direct-writes=0`、`--c5-08` 审计 `rc=0` | **已闭环 `C5-08`**，并已补齐 **`C5-07` 真机从已配置停止态启动的实机证据** |
| **L1-2** | **显示核心静默停泊与唤醒恢复（已完成：`0201` 实机闭环）** | 息屏 `operation=2` 释放 `fManagedConfigBandwidth`（`CN0 → 0`、`data=0x40000000`）→ 释放 `SweetMDSS-RSC`（`branch=7` OFF、`holders=0`）→ `MDP RCG` 切 `XO 19.2 MHz` → `AHB RCG` 切 `XO` → `disp_cc_pll1` 停入 STANDBY → 核心 `branch={9,8,2,1,0}` 依叶到根关断（10/10 显示 branch 全停）；亮屏严格逆序恢复 | `0201` 实机 3/3 完整循环、`+26` 笔 DISPCC 写/轮、`zero_mdss_mmio_while_quiescent=true`、`direct-writes=0`、`--l1-2` 审计 `rc=0` | 已补齐 `branch=0/1/2/7/8/9` 真实关/开与 `CN0` 归零的实机覆盖，为 **`L1-3`（`C5-03`）** 扫清全部域内时钟/总线阻塞 |
| **L1-3** | **`C5-03` 真塌缩 + `C5-02` 真冷上电 + display ARC 降票 + `C8-07` 冷重建（已完成：`0202` 实机闭环）** | 息屏 `operation=2` 在 `L1-2` 全部核心时钟/PLL1/RCG/RSC/CN0 静默后，经 `IOQcomDispCC::collapseHandoffDomain()` 真塌缩 `MDSS Core GDSC (0x3000)` 至 `PWR_ON=0`（`0xf822f000→0x7022f001→0x22f001`）并经 `IOQcomRPMhARC` 降低 `fManagedARC`（脱离 Turbo，`64/128/64`）；亮屏 `operation=3` 逆序重抬 ARC 回 Turbo（`64/384/384`）→ `powerOnHandoffDomain()` 真冷上电（`0x22f001→0xf822f000`, `cold-transition`, `polls=2`）→ 恢复核心时钟/PLL1/RCG/CN0/RSC → 观测硬件 POR 丢状态（`DISP_INTF_SEL 0x100→0`, `CTL0_TOP 0x20000→0x1f00`）并重跑 Display RSC v2 init + `SweetMDSSPipeline.inc` 补写 `DISP_INTF_SEL` 与完整 mode7 冷重建 | `0202` 实机 3/3 完整循环、`+28` 笔 DISPCC 写/轮（全环 131 笔连续对账）、`zero_mdss_mmio_while_collapsed=true`、`direct-writes=0`、`--l1-3` 审计 `rc=0` | **已同时实机闭环 `C5-03`（真塌缩）、`C5-02`（真冷上电）与 `C8-07`（硬件 POR 观测与冷重建）** |
| **L1-4** | **`C9-04` + `C9-05`（已完成：`0203` 实机闭环）** | 彻底删除 `SweetMDSSNoC.inc` 与 `SweetDispRscDoor.{h,cpp}` 中退役的非委派直写 display RSC/GIC 路径与 `[MM1, MM0]` 旧双账本回退分支（`SweetMDSSCore/Clock/NoC` 全部 `dp_wr=0`），并发布 [C9-05 正式时钟能力交付清单](C9-05-DELIVERY.md) | 仅删除不可达旧路径，保留未迁 `MC0`/`SH0`/`ACV` 与 `SweetMDSSLink.inc`；31/31 宿主机套件＋16/16 ARM64 交叉编译全绿；`0203` 实机 3/3 轮唯一路径闭环、`--l1-3` 审计 `rc=0`、零双 owner 诊断 | **已完成 `C9` 全部收口**，现可无缝转入低功耗第二层（USB/触控/UFS/后台止血）或 `C8-01/02/04` |

---

## 四、明确结论

1. **当前时钟能力已全面实机闭环封口（详见 [C9-05-DELIVERY.md](C9-05-DELIVERY.md)）**：
   - `GCC`（C2 8/8）、`apps RSC`（C3 8/8）、`RPMhCC/VRM/ARC/CN0`（C4 9/9）、`DISPCC + display RSC + [MM1,MM0]`（C6 14/14）、`L1-1 / C5-08 + C5-07 STANDBY 重启`（`0198`）、`L1-2` 显示核心静默停泊与唤醒恢复（`0201`）、`L1-3`（`C5-03`/`C5-02`/`C8-07` `MDSS Core GDSC` 真塌缩 + 降 ARC + 真冷上电与冷重建，`0202`）及 **`L1-4`（`C9-04` 清理退役路径 + `C9-05` 交付封口，`0203`）**均已单写者归口并实机闭环。
   - 后续可按需进入**低功耗第二层（USB / 触控 / UFS / 后台止血）**、**`C8` 系统休眠**或 **冷插座 C-to-C PD 充电角色诊断**。
