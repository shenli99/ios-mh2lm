# C6：DISPCC 与现有显示资源逐项迁移

[返回总计划](../CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md)。各卡默认遵守[总计划 3.5 共享约束](../CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md#35-所有卡共享的默认约束)，卡内只写特有边界。状态：C6-01 与 C6-02 已在设备上**验收通过**（0156 抓只读 DISPCC 后端的成窗、登记、十三个探针与四条依赖拒绝，初始化写计数为零；0157 在同一只环里既复验了诊断清单的期限修正（清单从 0156-1 的第 4126 行挪到 0157-0 的第 314 行，补丁 `0261` 并入基线），又读出了 MDSS 自己读过的两处寄存器原值——`0x200c=0x221`、`0x20c8=0`／`0x20cc=0x100107`，`sel=1 div=7` 如实回 `hz=0 known=0`，补丁 `0262`）。C6 入口条件（b）（MDSS 时钟账本接口冻结）已于 2026-12-06 在基线 `424256c` 正式登记；**C6-03（`branch=7`, `0x4004`, `disp_cc_mdss_non_gdsc_ahb_clk`）已于 0180 实机收口**（自然启动中 `branch=7` 写入独家命中新 owner `IOQcomDispCC`，`direct-writes=0`、`owner-writes=1`）；**C6-08（`disp_cc_pll1`, `pll=1`, `0x1000`, `cc2:0x4`）已于 0181 实机收口**（自然启动 15 笔配置／启动／输出写全走 `IOQcomDispCC::writeRegister()`，实测 `mode=0xd0800005`/`user=0x7`/`opmode=0x1`/`direct-writes=0`）；**C6-09（`disp_cc_mdss_ahb_clk_src`, `root=0`, `0x22bc`/`0x22c0`, `cc2:0x6`）已于 0183 实机收口**（0182 实机抓出并修复 `CMD_DIRTY_CFG=0x10`，0183 自然启动 `CFG=0x40f` 与 `CMD 0x10→0x11` 两写独家命中 `IOQcomDispCC`，`direct-writes=0`）；**C6-07（MDSS core GDSC, `domain=0`, `0x3000`, `cc2:0x3`）已于 0184 实机收口**（自然暖启动 1 笔 HLOS 非塌缩持票 `0xf822f000` 独家命中 `IOQcomDispCC`，`direct-writes=0`，串联 `GDSC (1) → PLL1 (16) → AHB RCG (18) → branch=7 (19)`，显示与触摸正常；C6 实机收口 6/14）；**C6-03b（DSI0 全部 7 个显示 branch `0..6` / `mask=0x7f`）已于 0185 实机收口**（自然暖启动 PHY0 warm rebuild 6 笔 link gate 写 `OFF 5→6→4 (20..22)` + `ON 4→6→5 (23..25)` 独家命中 `IOQcomDispCC`，实测立即回读 `0x80000000` / `0x1`，`direct-writes=0`，C6-04 与 C6-05 底层 branch 单写者前置均已满足）；**C6-04（将 DSI0 租约调用绑定到公共 clock 句柄）已于 0186 实机收口**（`SweetMDSS` 通过 `SweetClockLeaseDoor` 绑定 7 个真实 `IOQcomClockHandle` 并独家从 `IOQcomClockProvider` 取得全部 3 路运行时 DSI0 租约 token `> 0x10000`：`dsi0-managed` `65537`/`65640`、`dsi0-panel`/`dsi0-dormant` `65538`/`65634`/`65639`、`dsi0-xfer` `65539..65546` 及静默限流续发至 `65633`，覆盖自然启动、多次亮度调节及完整息屏 `holders=0` → 亮屏恢复 `operation=3`，同时顺带在真机息屏/亮屏实测 `branch=3` `esc0` `0x2038` `writes=29/30` 零直写，MDP 扫描租约 `mdp=3/4` 保持本地隔离；C6 实机收口 **7/14**）；**C6-05（将 MDP 租约调用绑定到公共 clock 句柄）已于 0187 实机收口**（`SweetMDSS` 通过独立消费者组 `binding=2` 绑定 7 个真实 `IOQcomClockHandle` 并在自然启动、连续 `SWEET FB` 扫描／亮度调节、息屏排空 `holders=0` 与亮屏恢复 `operation=3` 全程独家从 `IOQcomClockProvider` 签发/归还/重取 `mdp-scanout` token `65539` → `65826`，零本地回退，新帧持续完成；C6 实机收口 **8/14**）。

## 阶段目标与退出条件

把当前已经运行的显示资源分批迁入公共接口。**本阶段只迁移所有权和调用边界，不新增冷初始化、最后使用者物理转换或重建算法。** C08／PD4 剩余能力仍按原计划验收。

**入口条件**：C6-01／02 只读卡可随时进行。C6-03 起的写交接卡须满足[总计划第 4 节](../CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md#4-阶段入口与依赖)的 C6 入口条件（PD4 收口，或已记录 MDSS 时钟账本接口冻结）；未满足时这些卡记 blockedBy=C6-entry。

### C6 入口条件（b）：MDSS 时钟账本接口冻结记录（2026-12-06）

- **冻结基线**：`424256c`（C5 已完成 10/12 实机收口至 C5-12，仅 C5-08/09 待 C6-08 PLL 交接）。
- **冻结范围（`SweetMDSSClock.inc` / `SweetDisplayClock.h`）**：
  - 租约账本字段：`fClockLeases[6]`、`fClockClient[6]`、`fClockReferences[10]`、`fClockOwnedMask`、`fClockKnownMask`、`fClockIssuedMask`、`fClockDirectWrites[10]`、`fClockVoteSettleAt`。
  - 租约与生命周期入口：`setupLocalClocks`、`retainLocalClocks`、`releaseLocalClocks`、`localClockStatus`、`advanceLocalClocks`、`finishLocalClocks`、`localClocksReady`、`prepareDisplayClients`、`startMDPClient`、`stopMDPClient`、`retainDSITransferClock`、`releaseDSITransferClock`。
- **冻结纪律**：此后 C6 逐项迁移期间，禁止在 C6 卡片之外并行修改上述显示时钟账本与生命周期逻辑；如需调整，必须先修订对应 C6 卡片边界与所有权表，严禁出现双 writer。

每次转交一个寄存器资源集之前，必须列明旧／新方、在途条件、保留票和不可逆边界；可采用“下一次启动只启用新 owner”的切换，不能在线强抢。共享 CC 窗口可以只读重叠，实际写操作必须逐资源唯一。

C6-07／08／09 分别记录“绑定／只读通过”和“写交接实机通过”。自然路径未执行写操作时，该卡的写交接目标仍为未验，不能把整卡标为实机完成；后续若会执行该操作，必须先补齐写交接证据，否则保持该操作禁用。不得让仅查询命中新 owner 的证据升级为控制能力通过。

### C6-01 初始化只读 DISPCC 后端

- **目标**：建立 IOQcomDispCC 并取得基础 MMIO／设备资源。
- **前置**：C0-02、C1-02；域外配置访问条件已核实。
- **需求与边界**：只登记资源与能力，不从 MDSS 接管写入，不启动／重配 PLL，不读取尚不可访问的域内寄存器。
- **本地检验**：错误映射／变体、访问依赖缺失和 stop 清理；初始化写计数为零。
- **实机检验**：后端 Ready、窗口与实际资源一致，旧显示首次接管仍成功。
- **预期结果**：DISPCC 服务存在；旧 owner 继续写，能力不虚报。
- **失败归属**：C6-01 map／access／register。

#### 实机证据：0156 dispcc 档（C6-01 第一次上机，2026-11-29）

默认档树＝C3-08 默认树 + 一个 `sweet,dispcc` 节点：`reg` 取 MDSS 第二段同址同长（`0xaf00000`／`0x20000`），`sweet,dispcc-abi=1`、
`sweet,dispcc-variant=0x8150`，无子节点；打包脚本 `out-bs/mk16k-0156.sh` 在生成时押这棵树的摘要 `140f2fa1…`，并逐条核过它与 `sweet,mdss`
的窗口一致。同一棵树还带 `sweet,clock-diag`，于是 provider 会在启动后枚举一个**不是它建的**控制器。镜像
`boot-16k-0156-gpioirq-panel-pipeline-dispcc.img`＝`7a814029…`（35 545 088 B），内核 `kernel.development.mh2lm-0156-gpioirq-panel-pipeline`
＝`81b009c4…`（18 031 896 B），补丁 `0259`（后端）／`0260`（证据访问器）；一次 `fastboot boot` 进桌面。
环 `logs/sweetlog-0156-1.bin`（`ce683103…`、4 198 400 B、`total=390154`、`flush_sequence=45`、未回绕、4676 行）。

**后端只说五句话，两只环里逐字节相同。** `planID=C6` 的五行在 0156-0（早抓）与 0156-1（晚抓）里完全一致：

- `phase=map result=0 physical=0xaf00000 length=0x20000 vbase=0`——`vbase=0` 是映射 API 的返回值，后端没有解引用这块窗口（MDSS 仍在写它的 GDSC／clamp）。
- `phase=access result=0 declared=cc1:0x0 bit=0x2 gate=admission`——依赖声明落在 GCC 控制器第 0 号位（`1u<<kIOQcomCCGCC`），由 admission 门裁决，不是被忽略。
- `phase=clock resource=cc2:0x1 consumer=dispcc kind=1 halt=1 caps=0x1 parents=1 domain=0 access=0x2 offset=0x200c pinned=1`（`disp_cc_mdss_mdp_clk`，`offset` 即厂商 `enable_reg`）
- `phase=clock resource=cc2:0x2 consumer=dispcc kind=2 halt=2 caps=0x1 parents=4 domain=0x1 access=0x2 offset=0x20c8 pinned=0`（`disp_cc_mdss_mdp_clk_src`，`offset` 是 `cmd_rcgr`，四个父、CX 域）
- `phase=register result=0 controller=cc2:0x0 clocks=2 writes=0`——登记两个 descriptor、零次存储；provider 侧另有 `cc2:0x0 … generation=2` 与 `cc7:0x0 … generation=3`。

全环没有 `phase=stop`（驱动在本次启动里不卸载），也没有任何一条失败 detail（`missing-dispcc-abi`／`variant-mismatch`／`window-absent`／
`address-mismatch`／`length-short`／`provider-absent`／`registration-refused`／`already-started` 都不出现）。

**清单把每个注册过的资源各绑一次、各问一次 enable，四条被依赖拒绝。** 收尾行 `phase=diag-done result=0 detail=zero-writes writes=0
controllers=3 probes=13`（四个合成探针 + GCC 七个 + DISPCC 两个）；清单独占的登记行是 `resource=cc7 consumer=sweetclock-diag phase=diag
result=0 detail=backend-registered`——裸槽位才是它的拼法，带 `:0x0` 的是 provider 的 `phase=register` 行。

| 资源 | 消费者 | 拒绝 | `depReason` |
| --- | --- | --- | --- |
| `cc7:0x3` | `diag-orphan` | `-536870184` NotReady | `parent-clock-absent` |
| `cc7:0x4` | `diag-domain` | NotReady | `domain-absent` |
| `cc1:0x5` | `gcc_pdm2_clk_src` | NotReady | `domain-absent` |
| `cc2:0x2` | `disp_cc_mdss_mdp_clk_src` | NotReady | `domain-absent` |

其余九个回 `-536870201` Unsupported／`detail=capability-absent`：清单的控制器没有写路径，enable 落到基类。四条拒绝各配一条 WARN，全环 WARN 就这四条。

**DISPCC 那两个 descriptor 的答案**：`cc2:0x1` `state=-536870201`（只读卡不解码 state，如实回 Unsupported）、`deps=0 depReason=ready`、
`enable=-536870201`；`cc2:0x2` `state=-536870201`、`deps=-536870184 depReason=domain-absent`、`enable=-536870184`。
合起来是「能说自己是谁、能说 CX 域没人供、不在 CX 里读寄存器」——正是 C6-01 允许的全部。

**这张环抓到 driver 一处时序错误，也纠正了本卡对「五秒后」的假设。**

- 0156-0（`64d54d47…`、`total=311685`、`flush_sequence=8`、3870 行）里已经有 `exec xpcproxy`、`exec IMDMessageServicesAgent` 这些用户态行，
  五行 C6 行齐全，但**清单一条也没有**（`sweetclock-diag` 计数 0）。0156-1 是同一镜像抓得更晚的一只（`flush_sequence=45`），清单完整。
  也就是说，清单并不在五秒后出现。
- 原因在 `IOQcomClock.cpp:385`：`thread_call_enter_delayed(fDiagCall, mach_absolute_time() + kIOQcomDiagDelayNs)` 把纳秒当成刻度，
  加在一个绝对时刻上。本机 timebase 是 19 200 000 Hz（ADT `/device-tree/cpus/cpu0…7` 的 `timebase-frequency=0x0124f800` 覆盖
  `pe_identify_machine.c:68` 的 24 MHz 默认值），5e9 刻度＝**260.4 s**，不是 5 s。0156 那只内核里仍是这一行。
- 修法（补丁 `0261`）：先用 `nanoseconds_to_absolutetime(kIOQcomDiagDelayNs, &delay)` 换成刻度，再加到 `mach_absolute_time()` 上。
  宿主 fixture 过去把这个替换函数写成 1:1（`*p = n`），还把 `thread_call_enter_delayed` 直接改成原地调用、丢掉截止时刻，所以纳秒当刻度也全绿。
  现在三只 fixture 都按 19 200 000 Hz 记下截止时刻，断言 `deadline == start + 5 × 19200000` 且 `!= start + 5000000000`，并直接查源文本禁止
  `mach_absolute_time()+kIOQcomDiagDelayNs` 再现；两个方向都做过变异（还原成裸加法、把 delay 折半）确认会红。
  **这条 5 s 期限要等下一只环复验**，本卡只以 0156-1 证明「清单会跑完整」。
- 清单还有一处形状事实：13 个探针里 7 个是 GCC 的，每个 `phase=bind` 之后紧跟该 clock 自己的 `phase=decode`（`QueryConfig` 让 GCC 后端
  把它再解码一遍，启动首轮那七条只在 C2 段出现一次），而 DISPCC 的两个探针**不产生任何** `phase=decode`——只读卡答的是已经解码过的 descriptor。
  审计器起初按「全环 decode 恰好 7 条」判，被这张环否决；现在按「每个 GCC 探针在自己的 bind→handle 窗口里恰好一条 decode、显示后端一条也不许有」
  判，第二遍的九个字段还要与第一遍逐字段相等（相等才算没被写动），并额外要求每个 bind 的 `generation` 等于该槽位 `phase=register` 公布的那个数。

#### 实机验收：0156 dispcc 档（C6-01 收口，2026-11-29）

`python3 audit-clock-log.py --c2-03 --allow-baseline-drift --c6-01 logs/sweetlog-0156-1.bin` 得 **rc=0**：81 条时钟行、4 WARN、0 ERROR，
四条 WARN 全是上面那张表的拒绝；`display.window`＝`0xaf00000`／`0x20000`／`vbase=0`，owner 行就是 MDSS 第 92 行那块；`registration`＝
`cc2:0x0`、`clocks=2`、`writes=0`；`listing`＝13 个探针／3 个控制器／13 次绑定／0 次存储；`release`＝「没发生，provider 活得比这次启动长」。
GCC 侧 `maps=4 snapshot=11 decode=7 variant=0x8150 reads=19 writes=0`，与 C3-08 的 0154 逐值相同——0156 只是多了一个节点，没动 GCC 的路。
基线漂移为空表，`baseline_regression` 报「none of kind」。

宿主侧同步收紧后全部重跑：`test-mh2lm-dispcc-backend.py`、`test-mh2lm-clock-provider.py`、`test-mh2lm-gcc-backend.py` 三只 PASS；
`check-c6-ring.py` 用 0154 的真实环加一段清单做正例，另有 51 个各破一处的变体，**52 个变体全部判定完毕、0 个漏网**——正例 rc=0，
其余每一个都被可读的断言拒绝（含这次新加的「少解一次／多解一次／第二遍字段不同／显示后端也解码／bind 的 generation 不是本槽位的」五类）。
全套宿主测试串行 68 PASS／10 FAIL，与 `0260` 的那份清单逐条相同，没有新失败。

**未覆盖项**：C6-01 只到「成窗 + 登记 + 零写」；它不取任何写所有权（`cc2:0x2` 在 CX 域里仍回 NotReady），不解码任何 state，也不打开诊断
（`sweet,clock-diag` 是这只测试树独有的，产品树不带）。`cc2:0x1` 的 `caps=0x1`（只有 QueryConfig）与 `pinned=1` 是照厂商表登记的事实，
不是能力升级；要把它变成可查询的 rate／gate，是 C6-02 的事。

**C6-01 由此收口**：只读后端在设备上建立了与 MDSS 同址同长的一页、登记了两个 descriptor、被清单当普通控制器枚举并如实回答、
初始写计数为零、没有一次解引用或存储；同一轮环把诊断清单的期限单位错误连同宿主 fixture 的盲点一起抓了出来，修正留在 `0261`，
下一只环确认五秒后再把这条并进来。

### C6-02 查询一个正在使用的显示时钟配置

- **目标**：让 DISPCC 的只读解码与现有 MDSS 对一个 clock 的认识一致。
- **前置**：C6-01、C1-03；样本访问条件成立。
- **需求与边界**：只读 parent／rate／gate 类型及继承状态；选择一种已有解码类型。新增类型先单独实例化 C9 扩展卡。
- **本地检验**：原始字段与现有解码逐项比对，未知状态不能猜默认值。
- **实机检验**：新旧查询来自同一模式／时间窗口，记录必要原始字段；不要求跨多次读取构造伪原子快照。
- **预期结果**：一个显示时钟的查询可信，尚未转交写权限。
- **失败归属**：C6-02 decode／snapshot-context。

#### 实现：0262 的只读解码（0157 实机通过）

C6-01 的成窗那一步不解引用，所以它无从回答任何 state；C6-02 的回答要从寄存器里来，就必须真的读。读的许可不是本卡自给的，而是这张板**自己的显示节点**
在同一启动里先读过同样的偏移：0156-1 第 107–108 行是 MDSS 的两次读——`admit branch=1 cbcr-offset=0x200c cbcr=0x221` 与
`admit parent branch=1 root=0x20c8 cmd=0 cfg=0x100107 m=0 n=0 d=0 intf-div=0`。同一窗口、同一组偏移、同一启动，于是只读访问的条件成立；
代码与文档都引用这一次访问，而不是引用「CX 域大概可以读」的推理。

**结构仍然是零写，而且更窄。** 成窗时只派生一个只读视图（`fWindow.base`，行里 `view=1` 是布尔，地址既不构成证据也不跨启动稳定），
文件里只有一处设备装载，就在 `readRegister` 里：先查视图非空、4 字节对齐、`offset+4` 不越过已校验的窗口长度，装载后 `dmb oshld`，
成功才 `fReads++`，任何一条不满足就 `fReadFailures++` 并回 NotReady——**拒绝不会把 0 交给调用者**。全文件 `*(volatile uint32_t *)`
计数为零，也就是说没有任何可写视图；"初始化写计数为零"因此从「窗口从不解引用」升级为「没有任何路径能存储，而读只有一条被计数的路」。

**解码与 C2-02 逐字段同型**，没有新造解码类型：

- branch：读 `enable_reg`（`0x200c`）一次。`bit0`＝`enableBit`、`bit31`＝`clockOffBit`；`haltTrusted` 取
  `entry->halt==kIOQcomHaltCheck`——`disp_cc_mdss_mdp_clk` 在厂商表里是 `clk_branch2_ops`＋`BRANCH_HALT`，位 31 是硬件自己的答复，这一点与
  C2-02 对 voted 分支的怀疑一致，不是放宽。`selected`＝声明的父（`disp_cc_mdss_mdp_clk_src`）。
- source：读 `cmd_rcgr`（`0x20c8`）与 `+0x4`（`0x20cc`）两字。`CMD` bit0＝`updatePending`、bit1＝`ROOT_EN`（RCG 的 enable）、bit31＝`ROOT_OFF`；
  `div = cfg & 0x1f`（`hid_width=5`）、`divX2 = div ? div+1 : 0`、`sel = (cfg>>8)&7`、`mode = (cfg>>12)&3`。`divX2` 的写法沿用
  `clk_rcg2_calc_rate`：字段为 0 表示未编码分频，不是「除以一」。
- 拒绝都带原始字段，且都不猜默认值：`sel` 不在 `disp_cc_parent_map_5`（0／1／4／5／7）→ `detail=src-invalid`＋BadArgument，并把看到的
  `sel` 写进 `selected.localID`；`mode != 0` → `detail=mode-unsupported`（本 descriptor `mnd_width=0`）；`updatePending` → `detail=update-pending`
  `known=0`；父不是 `P_BI_TCXO` → `detail=parent-rate-unknown` `known=0`；父是 XO 才给
  `configuredHz = divX2 ? (19200000*2)/divX2 : 19200000`。`hz` 一律打印，未知时是 `0`，并由 `known=` 说明它是未知而不是零频。
- branch 的 rate 取它**声明的源**的 `CFG`（同一后端、自己发布的资源），因为 `clk_branch2` 没有分频字段；branch 行因此把
  `src-sel`／`src-div` 一起打出来，读的人能看见两个操作数，而不是一个来历不明的数。branch 自身不设 `divX2`。

**宿主重放的是设备的原值，不是编出来的配置。** fixture 把 `regs` 种成 `0x200c=0x221`、`0x20c8=0`、`0x20cc=0x100107`，断言
`enable=1 off=0 src-sel=1 src-div=7 hz=0 known=0`（selector 1 是 `P_DISP_CC_PLL0_OUT_MAIN`，本后端没有发布这只 PLL，所以 rate 是未知）；
把 `CFG` 改成 `sel=0 div=7` 给 `hz=4800000`、`div=0` 给 `hz=19200000`（branch 也随之变成 4.8 MHz，证明它读的是源而不是常量）；
`CMD=1` 给 `detail=update-pending`；`sel=2` 给 `src-invalid`；`mode=1` 给 `mode-unsupported`；窗口不在时回
`phase=query … detail=window-absent` 且零次装载；`0x1ffc` 可读、`0x200e`（窗口内但不对齐）与 `0x20000`（越过末字）都被拒绝且不改写调用者的值。
变异测试两个方向都做过：去掉 `×2`、去掉对齐门、把任何父都当 XO 猜 rate、少一次计数，fixture 都红。

**能力上的不对称要写在明处。** `copyClockState` 现在会成功（清单行 `state=0`），但 `QueryRate` 仍不宣告（`caps=0x1`）：本机选中的 PLL0 未发布，
rate 多半是 Unknown，而一个大多数时候只能回答 Unknown 的能力不值得宣告。清单里两列因此出现差别——`state=0` 而 `deps` 仍对 RCG 回 NotReady／
`domain-absent`——它们是互相独立的判决：能说清它是谁、也能说清它现在的配置，不等于能在 CX 域里碰它。

**0157 要抓的**：两条 `phase=decode`（`cc2:0x1`、`cc2:0x2`）的 `src-sel`／`src-div`／`raw` 必须与同一环里 MDSS 自己那两行读值同源；清单两行
`state=0`；`phase=map … view=1`；`phase=register … writes=0` 与全环零存储不变。若 0157 的 `CFG` 仍是 `0x100107`，`hz=0 known=0` 必须原样出现；
若 MDSS 在这只环里报了别的 `sel`／`div`，解码行必须跟着变——那才是「同一模式、同一时间窗口」的证明，而不是回到旧值。

**有一行是这只产品打不出来的，而且这一点在宿主侧就先看到了。** `decodeBranch` 里「这个 branch 没声明父」的分支
（`detail=no-parent`）在源码里留着——将来若有登记成无父的 entry，它就该报这一行——但当前时钟表是 const 字面量，
唯一的 branch entry 声明了一个父，编译器（LTO／IPA）因此能证明该判断恒假，把分支和它的格式串一起删掉：0157 这只内核的
字符串表里没有这一行。所以打包门禁不钉它，改用 source 文本断言（`tools/tests/test-mh2lm-dispcc-backend.py`）；
用符号或字符串去钉一段编译器可以证明不可达的分支，只会把一个正确的内核拦在门外。这类「源码有、产物不可能有」的行要
按 source 钉，别按产物钉。

**同一只内核还带 `0261`。** 0156 那只内核里清单的期限仍是坏的那一行（`0261` 落在它之后），所以「启动五秒后出清单」这件事至今没有任何
一只环证明过；0157 从 `de34272` 打包，两条补丁同在一棵树里，一次启动同时判两件事：清单在该到的时候到了（十三行 `bind` 在环里，且环是
开机后几十秒内拉的，不是 260 s 之后），以及解码行按上面的规则和 MDSS 自己那两行读值同源。打包脚本 `mk16k-0157.sh` 由 0156 逐行推出，
除 `phase=map … view=1` 与十一条解码／拒绝格式串的门禁外没有别的差异——诊断节点、参数表、十棵更早的 ADT 树和全部钉住的摘要都是 0156 的，
所以这只环的差异只能来自这两条补丁。解码自身的拒绝集合（`src-invalid`、`mode-unsupported`、`update-pending`、`parent-rate-unknown`、
`register-read-failed`、`source-read-failed`、`window-absent`、`base-absent`）也一并进门禁：一条没有理由词的拒绝就是一次伪装成礼貌的崩溃。

#### 实机证据：0157 档（0261 与 0262 同树，一次启动判两件事）

环 `sweetlog-0157-0.bin`（4 198 400 B，sha256 `c2406496…`，正文字节 `323787`、`seq=8`、3 993 行、未回绕），内核
`11dab3c7…ee74bfe`（与 CI `SHA256SUMS` 一致，构建树源码与 `455a30f` 的 `dxb/xnu` 逐字节相同），镜像
`boot-16k-0157-gpioirq-panel-pipeline-dispcc.img`（`8478851f…`），ADT 仍是 `140f2fa1…`（本轮没有 ADT 变更）。
判据 `audit-clock-log.py --c2-03 --allow-baseline-drift --c6-02`：`baseline_drift` 为空、`clock_error` 为 0、`clock_warn` 为 4（就是清单里那四条拒绝）。

**`0261` 得到复验，而且是可数的。** 同一份清单在 0156-1 环里出现在第 **4126** 行（正文 4 677 行，几乎在末尾——那是 260 s 之后的事），
在 0157-0 环里出现在第 **314** 行（正文 3 993 行，开机就打印，环是在启动后几十秒内拉的）。清单自己的形状没变：
`phase=diag result=0 detail=backend-registered` → 13 行 `bind` → `phase=diag-done result=0 detail=zero-writes writes=0 controllers=3 probes=13`。
期限单位这一条到此为止，`0261` 并进基线。
同一件事还有一条不依赖行号的旁证：两只环的 `[WARN]` 集合完全相同（9 条，逐条同名同参数），**只有顺序变了**——0156-1 里四条时钟拒绝排在最后，
0157-0 里它们跳到最前面（在那三条 `SWEET FB SCANOUT` 与两条 USB 之前）。清单相对启动其余部分的先后被调回来了，而它说的话一个字没变。

**解码行与 MDSS 自己的两次读同源，同一启动、同一窗口、同一偏移：**

| | MDSS 自己读（0157-0 第 108–109 行） | 解码行（第 356／360 行） |
|---|---|---|
| `0x200c` CBCR | `0x221` | `0x221` |
| `0x20c8` CMD | `0x0` | `0x0` |
| `0x20cc` CFG | `0x100107` | `0x100107` |

于是 `sel=1`（`P_DISP_CC_PLL0_OUT_MAIN`）、`div=7`、`div2=0`、`mode=0`、`updatePending=0`。`hz` 打的是 **0**、`known=0`、`detail=parent-rate-unknown`——
选中的父是那只本后端没有发布、也没有任何卡发布过的 PLL0，所以这条路径下**没有数就是正确的答案**，判据 `agrees_with_owner` 为真、`rate.known` 为假。
这条不动摇 C6-02 的结论：本卡要的是「配置与现有 MDSS 的认识一致」，rate 的发布是 C6-05 之后的事。

**其余形状照 C6-01 的样子原样成立**：`phase=map … view=1`、`phase=register … writes=0`、全环零存储；清单里
`cc2:0x1` 与 `cc2:0x2` 的 `state` 都是 **0**（能回答），而 `cc2:0x2` 的 `deps` 仍是 `domain-absent`（CX 域里的那个资源还搬不动）——
两列是两个独立判决，能说清配置不等于能在域里碰它。四条拒绝仍是 `cc1:0x5`／`cc2:0x2`／`cc7:0x3`／`cc7:0x4`，理由词与本轮之前一致。

**读环时要划一条线。** 4 MiB 缓冲里正文字节之外的那段留着**上一只启动**的文本（同一次解码里还能看到 `state=-536870201`、即 C6-02 之前那只内核的清单），
它不是本环的内容，也不能当作故障位置：`total` 之外的字节属于上一轮，`raw[4096:4096+total]` 才是这一只环。

**C6-02 由此收口**：只读解码在设备上读出了 MDSS 同一启动里读过的同一对寄存器原值，字段算术与厂商 `clk_rcg2`／`clk_branch2` 一致，
选中未发布父源时如实回 `known=0` 而不是猜一个频率，写计数为零、无一条路径能存储；同一次启动还顺带把 `0261` 的期限单位修正确认掉。

### C6-03 转交一个显示 branch 的寄存器所有权

- **目标**：一个已用 branch 仅由 DISPCC 后端执行原有操作。
- **前置**：C6-02、C0-02；该 branch 算法在 C2／C9 已验或复用原 MDSS 算法。
- **需求与边界**：固定一个 branch 及旧租约账本；只搬迁执行位置，保留 enable／voted／settle 规则。MDSS 暂通过兼容调用使用它；不同时改 DSI／MDP 生命周期。每个额外 branch 另建 C6-03a／b 等独立卡及实机记录。
- **本地检验**：旧写路径消失，新旧操作轨迹相同；未排空、保留资源和部分失败处理一致。
- **实机检验**：该 branch 的一次原有自然请求命中新 owner，旧 writer 计数不再增长，画面及相关生命周期保持。
- **预期结果**：一个 branch 的单写者迁移通过；其余 branch 仍按所有权表管理。
- **失败归属**：C6-03/<branch-ID> handoff／write／completion。

#### C6-03 迁移对象、本机验证与 0180 实机收口（`branch=7` / `0x4004`，2026-12-06）

- **迁移对象与交接单**：
  - **资源**：`branch=7`（`disp_cc_mdss_non_gdsc_ahb_clk`，CBCR `0x4004`，`BRANCH_VOTED`，`IOQcomDispCC` 侧资源 ID `cc2:0x5`）——0179 实机环（第 2385～2389 行）已证其余 9 个显示 branch 均由 ABL 继承开启，唯有 `branch=7` 在每次自然启动中执行真实硬件寄存器写入（`owned=0x80`），因此作为首张单 writer 迁移卡可在首次真机启动直接验证自然路径写交接。
  - **旧方 → 新方**：`SweetMDSSClock.inc`（旧直接 `dp_wr(dp_dispcc, 0x4004, ...)`）→ `IOQcomDispCC::voteHandoffBranch()`（经 `IOQcomDispCC::writeRegister()` 唯一写辅助执行，通过单 owner `SweetDispBranchDoor` 发布）。
  - **在途条件与不可逆边界**：`IOQcomDispCC::start()` 验证并映射 `0x0af00000/0x20000` 后在 `phase=register` 前发布 `SweetDispBranchDoor`（零写，`phase=branch-handoff ... writes=0`），`stop()` 在解除窗口映射前先持门锁撤回；第二 owner 抢占按 `ExclusiveAccess` 拒绝。`SweetMDSSClock.inc` 中 `i==kSweetDispBranchNonGdscAhb` 分支彻底消除 `dp_wr`，若新 owner 缺席或已停止，直接失败且零直接回退写入（`fClockDirectWrites[7]==0`）；释放失败时保留 `fClockOwnedMask` 不假称已释放；写后 `CLK_OFF` 超时保留 `fClockOwnedMask`/`fClockIssuedMask` 与回读诊断证据；`enable`/`voted`/10 µs `settle` 规则与既有租约账本完全保留。
- **本机验证（已通过）**：
  - **源码与单 writer 静态断言＋端到端宿主测试**：`tools/tests/test-mh2lm-dispcc-branch-handoff.py`（真实 `IOQcomClockProvider`＋`IOQcomDispCC`＋`SweetDispBranchDoor`＋`SweetMDSS`/`SweetMDSSClock.inc` 同编，ASan/UBSan PASS）：覆盖 0179 同形零回读自然接管（`registerWrites==1`, `fClockDirectWrites[7]==0`, `SweetScanoutActive`）、保留非 bit0 位（`0x2000`）＋共享引用＋末位释放 10 µs `settle`、单 owner 门互斥与伪造撤门拒绝、acquire/release 两端缺 owner 零回退拒绝与所有权保留、未发布 branch/未映射窗口拒绝、写后超时保留与 ≤254 B 日志预算。
  - **回归测试**：`test-mh2lm-dispcc-backend.py`、`test-mh2lm-clock-domain.py`、`test-mh2lm-clock-pll.py`、`test-mh2lm-clock-provider.py`、`test-mh2lm-gcc-backend.py`、`test-mh2lm-rpmhcc-backend.py`、`test-mh2lm-clock-rate-arb.py`、`test-mh2lm-clock-scale-up.py`、`test-mh2lm-clock-scale-down.py`、`test-mh2lm-rsc-clock-votes.py`、`test-mh2lm-voted-halt-completion.py`、`test-mh2lm-clock-write-readback.py`、`test-mh2lm-clock-timeout-diagnostics.py`、`test-mh2lm-rsc-local-reset-evidence.py`、`test-mh2lm-display-clocks.py`、`test-mh2lm-display-noc.py`、`test-mh2lm-display-core.py`（共 18/18 PASS）。
  - **变异检验**：9/9 独立变异全杀（100%，含 `M1` 回退直接 `dp_wr`、`M2` 绕过 handoff、`M3` 破坏无关 CBCR 位、`M4/M5` 门互斥/伪造撤门、`M6` 跳过 `stop()` 撤门、`M7/M8` 跳过 ID/窗口门、`M9` 零写拒绝误标 `owned`）。
  - **ARM64 交叉编译**：基于 `artifact-0179/buildtree` 真 XNU 宏/头环境编译 `SweetDispBranchDoor.cpp`（3,080 B / 24 符号）、`IOQcomDispCC.cpp`（54,240 B / 492 符号）、`SweetMDSS.cpp`（310,128 B / 1,571 符号）、`IOQcomClock.cpp`（199,704 B / 991 符号）全部 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-03` ＋ `make-c6-03-ring.py` ＋ `selftest-c6-03-auditor.py`（3/3 实编 C++ 产物行逐字节一致、14 合成环变体 1 正 13 负、与真 0179 环双向范围检查）全部 PASS。
- **0180 实机收口证据（2026-12-06）**：
  - 内核 `kernel.development.mh2lm`（`18,204,088 B`，SHA256 `663c3b6c…`，`SHA256SUMS: OK`，构建树全部 13 份源码与 `0f53f65` 逐字节一致）；打包脚本 `out-bs/mk16k-0180.sh`（新增 9 条 C6-03 符号门＋12 条字面量门；拿 `0179` 内核负向门禁报缺 `__Z22sweet_disp_branch_doorv`；两趟 19 张镜像逐字节一致）；主图 `boot-16k-0180-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `8ad12d65…`，FAT 抽回 `kernel.macho`/`kernel.macho.adt` 逐字节核对通过）；`fastboot boot` 一次进桌面，显示、触摸正常。
  - 真环 `logs/sweetlog-0180-0.bin`（SHA256 `ae6a189b…`，`4,198,400 B`，`total=705954` / `flush_sequence=10` / 未回卷，7,836 行）经十六旗标链（含 `--c6-03`）审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0180-c6-03.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=206`（较 0179 净增本卡 2 行）、`console_rows.longest=251/254`。
  - **关键实机行序**：第 202 行 `IOQcomDispCC` 零写发布单写者门 `planID=C6 resource=cc2:0x5 owner=dispcc phase=branch-handoff result=0 branch=7 cbcr=0x4004 mode=voted writes=0`（位于第 201 行 `pll-publish` 与第 203 行 `dispcc phase=register clocks=2 writes=0` 之间）；第 536 行 `diag-done writes=16` 不变；第 2428 行自然显示接管命中新 owner `planID=C6 resource=cc2:0x5 consumer=SweetMDSS phase=branch-write result=0 branch=7 cbcr=0x4004 enable=1 before=0 want=0x1 immediate=0 stores=1 writes=1`；第 2429 行 `SWEET MDSS CLOCK: branch-handoff branch=7 owner=IOQcomDispCC enable=1 before=0 want=0x1 immediate=0 direct-writes=0 owner-writes=1`（证清旧 writer 计数保持 0）；随后第 2430／2432／2434 行 `voted branch=7 enable=1` → `voted halt complete branch=7 cbcr=0 request-issued=1` → `token=2 state=2 mask=0x381 owned=0x80` 完整收束，`verdict.disp_branch_handoff.evidence=proven` / `card_evidence=true` / `unexpected=false`。
  - **双向不兜底实测成立**：真 `0180` 交 `--c5-12` 拒（报含 C6-03 行），真 `0179` 交 `--c6-03` 报 `predates C6-03`，`--c5-12` 仍收真 `0179`。
  - **边界诚实说明**：`0180` 自然启动仅执行 `branch=7` 的 `enable=1` 路径；末位 `enable=0` 释放及 10 µs settle、缺 owner 零回退拒绝与超时保留已在宿主 ASan/UBSan 真实双端测试与 9/9 变异中覆盖，待后续实际显示停用／休眠路径再补实机释放样本；其余显示 branch（0..6, 8..9）仍按既有所有权表由 `SweetMDSS` 持有。

#### C6-03b DSI0 全部 7 个显示 branch（`0..6` / `mask=0x7f`）单写者迁移与 0185 实机收口（2026-12-06）

- **为何先做 C6-03b 再做 C6-04**：C6-04 显式要求「前置：DSI0 所需 branch 全部分别完成 C6-03 实例」。`SweetClockDSI0`（`mask=0x7f`）覆盖 `branch 0..6` 共 7 个 `BRANCH_HALT` 时钟（且 `branch 4/5/6` 在每次自然暖启动 PHY0 warm rebuild 中由 `SweetMDSSLink.inc` 真实写入 6 笔），此前仅 `branch=7`（RSC）完成 C6-03。先将 `branch 0..6` 统一收归 `IOQcomDispCC` 单写者并在 `0185` 实机闭环，同时满足 C6-04 与 C6-05（MDP `0..2` 为 `0..6` 子集）的全部底层 branch 单写者前置。
- **迁移对象与交接单**：
  - **资源（7 个 DSI0 branch，`mask=0x7f`）**：
    - `branch=0`：`disp_cc_mdss_ahb_clk`（`0x2080`，`cc2:0x7`）——暖启动由 ABL 继承开启；移除 `SweetMDSSClock.inc` 与 `SweetMDSSCore.inc`（冷 `CoreBranches`）全部直写。
    - `branch=1`：`disp_cc_mdss_mdp_clk`（`0x200c`，复用 C6-01/02 `cc2:0x1`）——暖启动由 ABL 继承开启；移除 `SweetMDSSClock.inc` 与 `SweetMDSSCore.inc`（冷 `CoreBranches`）全部直写。
    - `branch=2`：`disp_cc_mdss_vsync_clk`（`0x2024`，`cc2:0x8`）——暖启动由 ABL 继承开启；移除 `SweetMDSSClock.inc` 直写。
    - `branch=3`：`disp_cc_mdss_esc0_clk`（`0x2038`，`cc2:0x9`）——暖启动由 ABL 继承开启；移除 `SweetMDSSClock.inc` 与 `SweetMDSSLink.inc`（`LinkULPSEntry`/`resumeLink` OFF/ON）全部直写。
    - `branch=4`：`disp_cc_mdss_byte0_clk`（`0x2028`，`cc2:0xa`）——**每次自然暖启动 PHY0 warm rebuild 真实关/开各 1 写**；移除 `SweetMDSSLink.inc`（`LinkLaneIdle`/`LinkRootWait`）全部直写。
    - `branch=5`：`disp_cc_mdss_byte0_intf_clk`（`0x202c`，`cc2:0xb`）——**每次自然暖启动 PHY0 warm rebuild 真实关/开各 1 写**；移除 `SweetMDSSLink.inc` 全部直写。
    - `branch=6`：`disp_cc_mdss_pclk0_clk`（`0x2004`，`cc2:0xc`）——**每次自然暖启动 PHY0 warm rebuild 真实关/开各 1 写**；移除 `SweetMDSSLink.inc` 全部直写。
  - **未迁范围**：RSC 专用 `branch=8`（`0x400c`）与 `branch=9`（`0x4008`）仍由 `SweetMDSSClock.inc` 持有，`IOQcomDispCC` 拒绝（`branch-not-owned`）；PHY0 PLL（`0x0ae94400`）、link RCG（`0x2110`/`0x2098`）、`0x2128` 分频器与 `0x8000` misc 均保持不动。
  - **在途条件与不可逆边界**：`IOQcomDispCC::publishBranchHandoff()` 在既有 C6-03 `branch-handoff` 后零写发布 `phase=dsi-branch-handoff result=0 mask=0x7f branches=7 mode=halt writes=0`（位于 `dispcc phase=register clocks=2 writes=0` 之前，保持 C6-01/C6-02 两钟清单不变）；`voteHandoffBranch()` 复用既有唯一 `writeRegister()`（全文件 `writeRegister(` 计数保持 10、`*(volatile uint32_t *)` 保持 1），保留全部无关 CBCR 位并输出 `phase=dsi-branch-write`；`SweetMDSSLink.inc`（`linkHandoffBranch`）、`SweetMDSSCore.inc`（`CoreBranches`）与 `SweetMDSSClock.inc`（`sweet_disp_branch_is_handoff(i)`）对 `0..7` 彻底清零直接 `dp_wr` 与回退写（`fClockDirectWrites[0..7]==0`）。
- **本机验证（已通过）**：
  - **端到端宿主测试（ASan/UBSan）**：`tools/tests/test-mh2lm-dispcc-dsi-branch-handoff.py`（真实 `IOQcomClockProvider`＋`IOQcomDispCC`＋四扇真实交接门＋`SweetMDSSLink`/`Core`/`Clock` 同编）：验证 0185 同形自然暖启动 25 笔累计写（`GDSC 1 + PLL1 15 + AHB RCG 2 + branch7 1 + link OFF 5/6/4 (20/21/22) + link ON 4/6/5 (23/24/25) → SweetScanoutActive`）、全 7 支 branch（含 `0/1/2/3` 及冷 `CoreBranches`）零直写与非 bit0 位保留、撤门／中途撤门零回退拒绝、`branch=8/9/10` 及未映射窗口零写拒绝与 ≤254 B 日志预算；既有 13 套 DISPCC/MDSS 回归套件（含 `dsi-link`、`display-core`、`display-clocks`、`display-noc`、`rsc-clock-votes`、`voted-halt-completion` 及 C6-03/07/08/09）14/14 全绿。
  - **变异检验**：10/10 独立变异全杀（100%，含 Link 关/开回退直写、CoreBranches 回退直写、Clock 仅迁 branch7、破坏无关 CBCR 位、错误偏移、放行未迁 branch8、跳过窗口门、跳过发布行、交换 link 顺序）。
  - **ARM64 交叉编译**：基于 `artifact-0184/buildtree` 真 XNU 宏/头环境编译 7 份内核源文件（`SweetDispBranchDoor.cpp` 10,936 B / 23 符号、`SweetDispPllDoor.cpp` 13,024 B / 24 符号、`SweetDispRcgDoor.cpp` 13,224 B / 24 符号、`SweetDispDomainDoor.cpp` 12,904 B / 24 符号、`IOQcomDispCC.cpp` 331,968 B / 572 符号、`SweetMDSS.cpp` 1,091,928 B / 1,560 符号、`IOQcomClock.cpp` 612,624 B / 926 符号）全部 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-03b`（隐含 `--c6-07`）＋`make-c6-03b-ring.py`＋`selftest-c6-03b-auditor.py`（13/13 实编 C++ 产物行逐字节一致、18 合成变体 1 正 17 负、与真 `0184` 环双向范围检查）及 `c6-07`/`c6-09`/`c6-08`/`c6-03`/`c5-12` 全部回归 PASS。
- **0185 实机收口证据（2026-12-06）**：
  - 内核 `kernel.development.mh2lm`（`18,223,656 B`，SHA256 `99151116…`，`SHA256SUMS: OK`，构建树全部 21 份源码与 `4790b68` 逐字节一致）；打包脚本 `out-bs/mk16k-0185.sh`（新增 C6-03b 符号门 `__ZN9SweetMDSS17linkHandoffBranchEjbPi` 与 12 条字面量门；拿 `0184` 内核负向门禁报缺 `__ZN9SweetMDSS17linkHandoffBranchEjbPi`；两趟 19 张镜像逐字节一致）；主图 `boot-16k-0185-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `91148001…`，内嵌 ramdisk 抽回 `kernel.macho` `99151116…` 与 ADT `8d69b945…` 逐字节核对通过）；`fastboot boot` 一次顺利亮屏进桌面、触摸与显示正常。
  - 真环 `logs/sweetlog-0185-0.bin`（SHA256 `ebe0d57d…`，`4,198,400 B`，`total=350635` / `flush_sequence=8` / 未回卷，4,119 行）经二十旗标链（含 `--c6-03b`）审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0185-c6-03b.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=222`（较 `0184` 净增本卡 1 行发布 + 6 行 `dsi-branch-write`）、`SWEET CLOCK` / handoff 最长行 `251/254`。
  - **关键实机行序**：第 205～210 行 `IOQcomDispCC` 依次零写发布 `branch-handoff` → `dsi-branch-handoff`（`resource=cc2:0x7 mask=0x7f branches=7 mode=halt writes=0`）→ `pll-handoff` → `rcg-handoff` → `gdsc-handoff` → `dispcc phase=register clocks=2 writes=0`；第 540 行 `diag-done writes=16` 不变；第 2413～2443 行串联 `GDSC (1) → PLL1 (16) → AHB RCG (18) → branch=7 (19)`；第 2597～2863 行自然 PHY0 warm rebuild 全部 6 笔 link gate 写入独家命中 `IOQcomDispCC`：
    - 关（第 2601～2608 行）：`branch=5`（`cc2:0xb`, `0x202c`, `enable=0`, `before=0x1 want=0 immediate=0x80000000`, `writes=20`）→ `branch=6`（`cc2:0xc`, `0x2004`, `enable=0`, `immediate=0x80000000`, `writes=21`）→ `branch=4`（`cc2:0xa`, `0x2028`, `enable=0`, `immediate=0x80000000`, `writes=22`）；
    - 开（第 2851～2858 行）：`branch=4`（`cc2:0xa`, `0x2028`, `enable=1`, `before=0x80000000 want=0x80000001 immediate=0x1`, `writes=23`）→ `branch=6`（`cc2:0xc`, `0x2004`, `enable=1`, `immediate=0x1`, `writes=24`）→ `branch=5`（`cc2:0xb`, `0x202c`, `enable=1`, `immediate=0x1`, `writes=25`）；
    - 全部 6 对 `SWEET MDSS LINK: branch-handoff` 均报 `direct-writes=0`，随后第 2863 行 `LINK configured` 与第 3396～3398 行 `SWEET MDSS DSI CLOCK` 正常完成，`verdict.disp_dsi_branch_handoff.evidence=proven` / `card_evidence=true` / `unexpected=false`。
  - **双向不兜底实测成立**：真 `0185` 交 `--c6-07` 拒（报含 C6-03b 行），真 `0184` 交 `--c6-03b` 报 `predates C6-03b`，`--c6-07` 仍收真 `0184`。
  - **边界诚实说明**：`0185` 自然暖启动中 `branch=4/5/6`（`byte0`/`byte0_intf`/`pclk0`）完成 6 笔真实关/开写交接（`branches_written_on_boot=[4,5,6]`）；`branch=0/1/2/3`（`ahb`/`mdp`/`vsync`/`esc0`）在暖启动到达即由 ABL 开启（`branches_inherited_only=[0,1,2,3]`，随后 `0186` 真机息屏/亮屏实测 `branch=3` 写入 2 笔），其旧直写路径均已彻底移除并经宿主 ASan/UBSan + 10/10 变异覆盖；C6-04（DSI0）与 C6-05（MDP）所需的全部底层 branch 单写者前置至此已全部实机闭环。

#### C6-03c 剩余 2 支显示 RSC branch（`branch=8` `0x400c` / `branch=9` `0x4008`，完成 10/10 全显示 branch 归口，0188 实机收口，2026-12-06）

- **为何先做 C6-03c 再做 C6-06**：C6-06 显式要求「前置：对应 RSC branch 已逐项完成 C6-03」。`SweetClockRSC`（`mask=0x381`）涵盖 `branch 0/7/8/9`，此前 `0/7` 已迁入 `IOQcomDispCC`，仅剩 `branch=8`（`disp_cc_mdss_rscc_ahb_clk`, `0x400c`, `cc2:0xd`, `BRANCH_HALT`）与 `branch=9`（`disp_cc_mdss_rscc_vsync_clk`, `0x4008`, `cc2:0xe`, `BRANCH_HALT`）两支。
- **迁移对象与单写者边界**：扩展 `SweetDispBranchDoor.h`（`kSweetDispBranchRsccAhb=8u` / `kSweetDispBranchRsccVsync=9u` / `kSweetDispBranchAllCount=10u`）与 `IOQcomDispCC.{h,cpp}`（新增 `cc2:0xd`/`cc2:0xe` 并保持 `kIOQcomDispClockCount=2`、`writeRegister(`=10、`*(volatile uint32_t *)`=1 不变），零写发布 `phase=rsc-branch-handoff mask=0x300 branches=2 mode=halt writes=0`（位于 `dsi-branch-handoff` 与 `dispcc phase=register` 之间），写路径输出 `phase=rsc-branch-write`；彻底删除 `SweetMDSSClock.inc` 中最后一条 `dp_wr(dp_dispcc, b.cbcr, want)` 路径，至此 `SweetMDSS` 对全部 10 支显示 branch（`0..9`, `mask=0x3ff`）实现 **零直接 CBCR 写**。
- **本机验证（已通过）**：
  - `tools/tests/test-mh2lm-dispcc-rsc-branch-handoff.py`（ASan/UBSan）覆盖发布序、`ownsHandoffClock(13,14)`、冷启 `branch=7/8/9` 开启与末位释放全走 `IOQcomDispCC::writeRegister()` 且保留非 bit0 位、撤门零回退拒绝、越界 `10/11/99` 与无窗口拒绝；全部 15 套 DISPCC／MDSS 宿主回归套件 15/15 全绿。
  - **变异检验**：8/8 独立变异全杀（100%）。
  - **ARM64 交叉编译**：基于 `artifact-0187/buildtree` 八文件交叉编译全 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-03c`（隐含 `--c6-05`）＋`make-c6-03c-ring.py`＋`selftest-c6-03c-auditor.py`（1/1 实编产物行逐字节一致、10 变体、与真 `0187` 环双向范围检查）全部 PASS。
- **0188 实机收口证据（2026-12-06）**：
  - 内核 `kernel.development.mh2lm`（`18,242,568 B`，SHA256 `6ca82dc8…`，`SHA256SUMS: OK`，构建树全部 88 份 `IOQcom*`/`Sweet*` 源码与 `0da9b85` 逐字节一致）；打包脚本 `out-bs/mk16k-0188.sh`（新增 C6-03c 门禁 `phase=rsc-branch-handoff`／`rsc-branch-write`；拿 `0187` 内核负向门禁拒收；两趟 19 张镜像逐字节一致）；主图 `boot-16k-0188-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `ade644e2…`，内嵌 FAT ramdisk 抽回 `kernel.macho` `6ca82dc8…` 与 ADT `8d69b945…` 逐字节核对通过）；`fastboot boot` 一次顺利亮屏进桌面，实测亮度调节与完整息屏/亮屏恢复全程无异常。
  - 真环 `logs/sweetlog-0188-0.bin`（SHA256 `230c6aa9…`，`4,198,400 B`，`total=521470` / `flush_sequence=17` / 未回卷，5,883 行）经全链（含 `--c6-03c`）审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0188-c6-03c.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=261`、`console_rows.longest=251/254`。
  - **关键实机行序**：第 187～193 行 `IOQcomDispCC` 依次零写发布 `branch-handoff (branch=7)` → `dsi-branch-handoff (mask=0x7f, branches=7)` → **`rsc-branch-handoff (resource=cc2:0xd, mask=0x300, branches=2, mode=halt, writes=0)`** → `pll-handoff` → `rcg-handoff` → `gdsc-handoff` → `dispcc phase=register (clocks=2, writes=0)`；第 2420～2426 行自然暖启动 `branch=7` 命中 `IOQcomDispCC`（`direct-writes=0`, `owner-writes=19`）并落地 `token=2 state=2 mask=0x381 owned=0x80`（`branch=8/9` 到达即由 ABL 继承开启，零写）；随后 DSI0（`binding=1`）与 MDP（`binding=2`, `mdp-scanout=65539` → OFF `holders=0` → ON `65578`）及 `branch=3..6` 息屏/亮屏全部走 `IOQcomDispCC` 零直写收束至第 5017 行 `operation=3 parked=0 data-restored=1 link-rebuilt=1`，`verdict.disp_rsc_branch_handoff.evidence=proven` / `card_evidence=true` / `unexpected=false`。
  - **双向不兜底实测成立**：真 `0188` 交 `--c6-05` 拒（报含 C6-03c 行），真 `0187` 交 `--c6-03c` 报 `predates C6-03c`，`--c6-05` 仍收真 `0187`。
  - **诚实边界与推进**：`0188` 自然暖启动 `branch=8/9` 由 ABL 继承开启（`branches_written_on_boot=[]`, `branches_inherited_only=[8,9]`），冷启开/末位关写已由宿主 ASan/UBSan ＋ 8/8 变异证明，且内核镜像中 `SweetMDSS` 对全部 10 支显示 branch 已零直写；C6 14 卡主进度保持 **8/14**（C6-03c 为子卡），C6-06 的全部底层 RSC branch 单写者前置至此已完全满足。

### C6-04 将 DSI0 租约调用绑定到公共 clock 句柄

- **目标**：DSI0 原有租约仅经统一入口取得其已迁移的时钟。
- **前置**：DSI0 所需 branch 全部分别完成 C6-03 实例；公共句柄／引用能力已验。
- **需求与边界**：只替换 DSI0 调用和 token 映射；租约覆盖、命令／暂停／HS／ESC 时序与原实现相同，不放宽 PHY PLL 或电源权限。
- **本地检验**：真实显示调用链及取消／暂停回归；API 切换前后命令／clock 转换轨迹一致。
- **实机检验**：DSI0 token 明确来自新入口，亮度命令及原有 OFF/ON 中 DSI 获取／归还命中；记录最后显示 lifecycle 结果。
- **预期结果**：一个实际消费者完成公共接口迁移，不宣称其他租约已迁。
- **失败归属**：C6-04 bind／lease／DSI-use；底层 branch 失败记录具体 ID。

#### C6-04 实现、本机验证与 0186 实机收口（2026-12-06）

- **迁移对象与架构边界**：
  - **统一入口门**：新增单 owner `SweetClockLeaseDoor.{h,cpp}`（接入 `iokit/conf/files.arm64`），由 `IOQcomClockProvider::start()` 零写发布、`stop()` 在持 `fLock` 之前撤回（所有留存 `IOQcomClockHandle *` 在释放 `fLock` 之后 `release()`，避免非递归 `fLock` 重入死锁）。
  - **真实公共句柄绑定**：`IOQcomDispCC::ownsHandoffClock(uint32_t localID)` 严格只对 C6-03b 已迁移的 7 个非 voted DSI0 branch（`cc2:0x7, 0x1, 0x8, 0x9, 0xa, 0xb, 0xc`，`mask=0x7f`）返回 `true`（拒绝 `cc2:0x5` voted 及未拥有 ID，零 MMIO，全文件保持 `writeRegister(`=10、`*(volatile uint32_t *)`=1）；`IOQcomClockProvider::acquireClockHandle()` + `bindConsumerClockGroup()` 为 `SweetMDSS` 绑定 7 个真实 `IOQcomClockHandle` 实例并记录控制器 `generation`，输出 `phase=dsi-bind`；`IOQcomClockProvider::withdrawController()` 调用 `consumerLeaseForget()` 使过期代次立即失效。
  - **不重叠 token 命名空间与零回退边界**：`kSweetClockLeaseTokenBase = 0x10000ULL`（65536），provider 签发的运行时 DSI0 租约 token 为 `65537, 65538, 65539…`，与 `SweetMDSS` 本地小号 token（`1, 2, 3…`）完全隔离且不扰动既有 `fNextToken` 计数。`SweetMDSSClock.inc` 将全部 3 路运行时 DSI0 租约——`fManagedClock`（`dsi0-managed`）、`fPanelDSIClock`（`client==1`，`dsi0-panel`/`dsi0-dormant`）、`fDsiTransferClock`（`dsi0-xfer`）——独家改走 `SweetClockLeaseDoor` → `IOQcomClockProvider`，**零本地 token 回退**；`stopLocalClocks()` 退出时 `unbind` 释放全部 7 个句柄。
  - **未迁范围（诚实隔离）**：早于 `IOQcomClockProvider::start()` 的 `fClockBootToken`（`token=1`）暖接管、`SweetClockCore`（`token=2`，`mask=0x381`）、MDP 扫描租约 `fMdpClock`（`client==2`，本地小号 token `< 65536`，留待 C6-05）、display RSC 租约 `fNoCClockToken`（留待 C6-06）以及 PHY PLL／电源权限均保持不动。
- **本机验证（已通过）**：
  - **端到端宿主测试（ASan/UBSan）**：`tools/tests/test-mh2lm-dispcc-dsi-lease-binding.py`（真实 `IOQcomClockProvider`＋`IOQcomDispCC`＋全部 5 扇真实门＋`SweetMDSS` 同编，零夹具门）：验证 0186 同形自然启动＋`setBrightness`/panel OFF・ON DCS 路径（`prov->fHandles==7`、`fManagedClock==65537`、`fPanelDSIClock==65538`、`fMdpClock==3` 本地隔离、`fDsiTransferClock==65539`、`registerWrites==25` 零多余 MMIO 写、`stop()` 后 `prov->fHandles==0` 零泄漏）、OFF/ON 释放重取＋取消/暂停（`fDsiPinned`）＋12 轮静默限流、无 provider / 无 DISPCC 全 3 路零回退拒绝且不改 `fClockNextToken`、运行中撤回 DISPCC 后 `generation-stale` 立即拒访、部分绑定失败零句柄泄漏回滚、单 owner 门互斥与 ≤254 B 日志预算；全部 20 套时钟／DISPCC／MDSS 宿主回归套件（含 `clock-provider`、`gcc`/`rpmhcc`/`dispcc`、`clock-domain`/`pll`/`rate-arb`/`scale-up`/`scale-down`、5 套 `dispcc-*-handoff`、`display-clocks`/`noc`/`core`/`dsi-link`/`rsc-clock-votes`/`display-service`）20/20 全绿。
  - **变异检验**：10/10 独立变异全杀（100%，含放行 voted 分支、跳过 `ownsHandoffClock`、跳过 `validateConsumerLease` 代次校验、跳过 `mask` 校验、部分绑定泄漏句柄、跳过 `consumerLeaseForget`、单 owner 门覆写、`retainDSITransferClock` 偷增本地 token、跳过 `stopLocalClocks` 解绑、跳过 `dsiTransferClockReady` 校验）。
  - **ARM64 交叉编译**：基于 `artifact-0185/buildtree` 真 XNU `.CFLAGS`＋`.CXXFLAGS` 环境编译 8 份内核源文件（`SweetClockLeaseDoor.cpp` 18,208 B / 28 符号、`SweetDispBranchDoor.cpp` 10,936 B / 23 符号、`SweetDispPllDoor.cpp` 13,024 B / 24 符号、`SweetDispRcgDoor.cpp` 13,224 B / 24 符号、`SweetDispDomainDoor.cpp` 12,904 B / 24 符号、`IOQcomDispCC.cpp` 336,064 B / 573 符号、`SweetMDSS.cpp` 1,101,928 B / 1,586 符号、`IOQcomClock.cpp` 660,184 B / 965 符号）全部 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-04`（隐含 `--c6-03b`）＋`make-c6-04-ring.py`＋`selftest-c6-04-auditor.py`（18/18 实编 C++ 产物行逐字节一致、18 合成变体 1 正 17 负、与真 `0185` 环双向范围检查）全部 PASS。
- **0186 实机收口证据（2026-12-06）**：
  - 内核 `kernel.development.mh2lm`（`18,258,688 B`，SHA256 `f60a4e91…`，`SHA256SUMS: OK`，构建树全部 23 份源码与 `23d9149` 逐字节一致）；打包脚本 `out-bs/mk16k-0186.sh`（新增 18 条 C6-04 符号门＋18 条字面量门；拿 `0185` 内核负向门禁报缺 `__Z22sweet_clock_lease_doorv`；两趟 19 张镜像逐字节一致）；主图 `boot-16k-0186-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `6408e352…`，内嵌 FAT ramdisk 抽回 `kernel.macho` `f60a4e91…` 与 ADT `8d69b945…` 逐字节核对通过）；`fastboot boot` 一次顺利亮屏进桌面，实测触摸、多次亮度调节与一次完整息屏/亮屏全程无异常。
  - 真环 `logs/sweetlog-0186-0.bin`（SHA256 `5f4af107…`，`4,198,400 B`，`total=506301` / `flush_sequence=10` / 未回卷，5,670 行）经二十一旗标链（含 `--c6-04`）审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0186-c6-04.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=256`、`console_rows.longest=251/254`。
  - **关键实机行序（覆盖自然启动＋多次亮度命令＋完整 OFF/ON 生命周期）**：
    - **启动绑定与接管（`operation=1`）**：第 2588～2589 行 `IOQcomClockProvider` 与 `SweetMDSS` 成对落地 `phase=dsi-bind result=0 binding=1 generation=2 handles=7 mask=0x7f first-handle=17`；第 2590～2592 行 `dsi0-managed` 取得 provider token `65537`（`holders=1`）并落地 `SWEET MDSS CLOCK: token=65537 state=2 mask=0x7f`；第 2593～2595 行 `dsi0-panel` 取得 `65538`（`holders=2`，`prepare ... dsi=65538 mdp=0`）；第 2614～2871 行 C6-03b PHY0 warm rebuild 6 写（`writes=20..25`, `direct-writes=0`）；第 2911 行 MDP 扫描租约保持本地小号 token `mdp=3`（`< 0x10000`，C6-05 隔离）；第 2918～2920 行 `dsi0-panel` 释放 `65538`（`holders=1`，`post-enable ... dsi=0 mdp=3`）；第 2939 行 `SWEET PANEL: token=1 complete operation=1`。
    - **亮度 DCS 命令与静默限流**：第 3434～4368 行前 8 轮 `dsi0-xfer` 获取/释放成对记录（`token=65539..65546`，`holders: 1→2→1`），第 8 轮后 `fDsiClockLogged==8` 触发静默限流，后续 ~87 次亮度命令继续经 `IOQcomClockProvider` 签发/归还（`65547..65633`）且零串口刷屏、零泄漏。
    - **完整息屏（`operation=2`）**：第 4599～4601 行 `dsi0-panel` pre-disable 取得 `65634`（`holders=2`）；第 4606 行释放本地 `mdp=3`；第 4632～4634 行释放 `dsi0-managed` `65537`（`holders=1`, `state=4`）；第 4644～4664 行 C6-03b 顺带真机实测 `branch=5/6/4` 与 **`branch=3`（`disp_cc_mdss_esc0_clk`, `0x2038`, `cc2:0x9`）** 全走 `IOQcomDispCC` 关闭（`writes=26..29`, `direct-writes=0`）；第 4674～4676 行 `dsi0-panel` unprepare 释放 `65634`（**`holders=0`**，`suspended=0x78`）；第 4750 行 `SWEET PANEL: token=2 complete operation=2 parked=1 data-parked=1 link-down=1 own-rails=0xc panel-released=0x3`。
    - **完整亮屏恢复（`operation=3`）**：第 4766～4768 行 `dsi0-dormant` 取得 `65639`（`holders=1`, `suspended=0x78`）；第 4849～5093 行 `branch=3/4/6/5` 全部经 `IOQcomDispCC` 重新开启（`writes=30..33`, `direct-writes=0`）；第 5097～5099 行 `dsi0-managed` 重新取得 `65640`（`holders=2`）；第 5478 行本地 `mdp=4` 恢复扫描；第 5531～5533 行 `dsi0-panel` post-enable 释放 `65639`（`holders=1`, `dsi=0 mdp=4`）；第 5538 行最后显示 lifecycle 结果记录为 `SWEET PANEL: token=3 complete operation=3 parked=0 data-parked=0 data-restored=1 link-down=0 link-rebuilt=1 own-rails=0xf panel-released=0`；审计 `acquires=13`、`releases=12`、`final_holders=1`、`verdict.disp_dsi_lease_binding.evidence=proven` / `card_evidence=true` / `unexpected=false`。
  - **双向不兜底实测成立**：真 `0186` 交 `--c6-03b` 拒（报含 C6-04 行），真 `0185` 交 `--c6-04` 报 `predates C6-04`，`--c6-03b` 仍收真 `0185`；并依据真机 `dsi0-dormant` → `dsi0-panel` 释放实况收紧审计角色配对规则（仅允许 `dsi0-dormant` 归并 `dsi0-panel`，拒绝跨角色释放），`selftest-c6-04-auditor.py` 全绿。
  - **进度推进**：C6 14 卡实机收口由 **6/14 → 7/14**（C6-01／02／03／04／07／08／09 实机收口，外加 C6-03b 子卡）；MDP（C6-05）与 display RSC（C6-06）保持未迁，待后续卡片独立迁移。

### C6-05 将 MDP 租约调用绑定到公共 clock 句柄

- **目标**：扫描使用的 MDP 租约经统一入口持有已迁移资源。
- **前置**：MDP 所需 branch 已逐项完成 C6-03；C6-04 普通路径稳定。
- **需求与边界**：只改 MDP 调用，保留 autorefresh／扫描／提交的原有引用范围；不改变 DMA buffer、帧提交或引用归零后的物理转换策略。
- **本地检验**：扫描持有、命令完成后仍扫描、停止排空等原合同；迁移前后转换轨迹一致。
- **实机检验**：新 MDP token 在真实扫描期间持续有效，停止／恢复事件与公共入口对应，最终新帧／FB complete 仍完成。
- **预期结果**：扫描消费者的接口迁移通过，C08 第5／6项剩余范围保持。
- **失败归属**：C6-05 bind／scanout-hold／release。

#### C6-05 实现、本机验证与 0187 实机收口（2026-12-06）

- **迁移对象与架构边界**：
  - **独立 MDP 公共句柄绑定组**：复用 C6-04 已验证的单 owner `SweetClockLeaseDoor` 与 `IOQcomClockProvider` 多消费者组表（`kIOQcomConsumerGroupMax=4`，零 ABI 变更）；`SweetMDSSClock.inc` 新增独立绑定 `fMdpClockBinding`（`ensureMdpClockBinding()`，消费者 `"SweetMDSS-MDP"`，以 `cc2:0x1` MDP 居首绑定全部 7 支扫描所需分支 `0..6` / `mask=0x7f`，严格保留 autorefresh／连续扫描原有引用覆盖）与 `fMdpCoreBinding`（`ensureMdpCoreBinding()`，绑定 `SweetClockCore` 3 支 `0..2` / `mask=0x07`）。
  - **全路径零本地回退**：`retainDisplayClient(2)`（`mdp-scanout`）、`displayClientHeld(token, 2)`、`releaseDisplayClient(2)` 与 `retainLocalClocks(SweetClockCore)`（`mdp-core`）全部独家经 `IOQcomClockProvider` 签发/校验/释放 `> 0x10000` 的 provider token，彻底消除 `retainDisplayClient` 中的本地 `++fClockNextToken` 回退；各租约槽通过 `fClockLeaseBinding[slot]` 精确绑定所属消费者组；`stopLocalClocks()` 退出统一解绑 `fDsiClockBinding`/`fMdpClockBinding`/`fMdpCoreBinding`。
  - **独立日志阶段与未迁隔离**：`IOQcomClockProvider` 对 `"SweetMDSS-MDP"` / `"mdp-*"` 独立输出 `phase=mdp-bind`、`phase=mdp-lease-acquire`、`phase=mdp-lease-release`（资源 `cc2:0x1`），与 C6-04 `dsi-*` 互不干扰；早于 provider 的暖接管 `fClockBootToken`（`token=1`）、display RSC 租约 `fNoCClockToken`（`SweetClockRSC` `mask=0x381`，留待 C6-06）以及 DMA buffer／帧提交／引用归零物理策略保持不动。
- **本机验证（已通过）**：
  - **端到端宿主测试（ASan/UBSan）**：`tools/tests/test-mh2lm-dispcc-mdp-lease-binding.py`（真实 `IOQcomClockProvider`＋`IOQcomDispCC`＋全部 5 扇真实门＋`SweetMDSS` 同编，零夹具门）：验证 0187 同形自然启动（`fMdpClockBinding==2`、`prov->fHandles==14` = 7 DSI0 + 7 MDP、`fMdpClock==65539`、`registerWrites==25` 零多余 MMIO 写）、亮度/DCS 命令完成后 `fMdpClock` 持续有效、完整 OFF/ON 停止排空（`holders=0`）与恢复重取（`token=65543`, `holders=1`）后新帧完成、直接 `SweetClockCore`（`mask=0x07`, 3 句柄）获取与释放、无 provider / 无 DISPCC 零回退拒绝、运行中撤回 DISPCC 令存活扫描租约即时失效（`generation-stale`）、`stop()` 解绑归零（`prov->fHandles==0`）及 ≤254 B 日志预算；全部 21 套时钟／DISPCC／MDSS 宿主回归套件 21/21 全绿。
  - **变异检验**：10/10 独立变异全杀（100%，含 `mdp-scanout`/`mdp-core` 回退本地 token、跳过 `client==2` 校验、跳过 `fMdpClockBinding`/`fMdpCoreBinding` 解绑、伪造释放、篡改 `mdp-bind`/`mdp-lease-*` 阶段名、错用 DSI 绑定组）。
  - **ARM64 交叉编译**：基于 `artifact-0186/buildtree` 真 XNU `.CFLAGS`＋`.CXXFLAGS` 环境编译 8 份内核源文件（`SweetClockLeaseDoor.cpp` 18,208 B / 28 符号、`SweetDispBranchDoor.cpp` 10,936 B / 23 符号、`SweetDispPllDoor.cpp` 13,024 B / 24 符号、`SweetDispRcgDoor.cpp` 13,224 B / 24 符号、`SweetDispDomainDoor.cpp` 12,904 B / 24 符号、`IOQcomDispCC.cpp` 336,064 B / 573 符号、`SweetMDSS.cpp` 1,106,704 B / 1,604 符号、`IOQcomClock.cpp` 661,888 B / 972 符号）全部 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-05`（隐含 `--c6-04`）＋`make-c6-05-ring.py`＋`selftest-c6-05-auditor.py`（12/12 实编 C++ 产物行逐字节一致、16 合成变体 1 正 15 负、与真 `0186` 环双向范围检查）全部 PASS。
- **0187 实机收口证据（2026-12-06）**：
  - 内核 `kernel.development.mh2lm`（`18,242,552 B`，SHA256 `e4757500…`，`SHA256SUMS: OK`，构建树全部 23 份源码与 `f93b70d` 逐字节一致）；打包脚本 `out-bs/mk16k-0187.sh`（新增 2 条 C6-05 符号门＋12 条字面量门；拿 `0186` 内核负向门禁报缺 `__ZN9SweetMDSS21ensureMdpClockBindingEv`；两趟 19 张镜像逐字节一致）；主图 `boot-16k-0187-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `4d548fbd…`，内嵌 FAT ramdisk 抽回 `kernel.macho` `e4757500…` 与 ADT `8d69b945…` 逐字节核对通过）；`fastboot boot` 一次顺利进桌面，连续显示刷新、触摸、多次亮度调节与息屏/亮屏全程无异常。
  - 真环 `logs/sweetlog-0187-0.bin`（SHA256 `14d8566b…`，`4,198,400 B`，`total=516500` / `flush_sequence=10` / 未回卷，5,862 行）经二十二旗标链（含 `--c6-05`）审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0187-c6-05.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=260`、`console_rows.longest=251/254`。
  - **关键实机行序（覆盖连续扫描＋亮度命令＋完整息屏/亮屏停止与恢复）**：
    - **独立绑定与首次扫描接管（`operation=1`）**：C6-04 DSI0 仍持 `binding=1`（`handles=7`, `first-handle=17`, `managed=65537`, `panel=65538`）；第 2892～2893 行 MDP 独立完成 `phase=mdp-bind result=0 binding=2 generation=2 handles=7 mask=0x7f first-handle=24`；第 2894～2895 行取得 `mdp-scanout` token **`65539`**（`holders=1`），随后 `SWEET MDSS CLIENT CLOCK: MDP held ... dsi=65538 mdp=65539` → `post-enable ... dsi=0 mdp=65539`；扫描期间持续完成多轮 `SWEET FB: swap 2..25` 与多次 `dsi0-xfer` 亮度命令（`65540..`），`65539` 全程保持有效。
    - **息屏停止排空（`operation=2`）**：第 4631 行 `pre-disable DSI held dsi=65796 mdp=65539` → 第 4635～4636 行 `phase=mdp-lease-release role=mdp-scanout token=65539 holders=0` 与 `SWEET MDSS CLOCK: mdp-lease ... op=release token=65539 holders=0` 成对落地 → 第 4638 行 `MDP released after scan/IRQ drain ... mdp=0` → 第 4776 行 `SWEET PANEL: token=2 complete operation=2 parked=1 data-parked=1 link-down=1`。
    - **亮屏恢复扫描（`operation=3`）**：第 5513～5515 行重新取得 `mdp-scanout` token **`65826`**（`holders=1`, `handles=7`）→ `MDP held ... dsi=65801 mdp=65826` → `post-enable ... dsi=0 mdp=65826` → 第 5557 行 `SWEET PANEL: token=3 complete operation=3 data-restored=1 link-rebuilt=1 own-rails=0xf` → 随后连续新帧 `SWEET FB: swap 5..24` 正常完成；审计 `acquires=2`、`releases=1`、`final_holders=1`、`verdict.disp_mdp_lease_binding.evidence=proven` / `card_evidence=true` / `unexpected=false`。
  - **双向不兜底实测成立**：真 `0187` 交 `--c6-04` 拒，真 `0186` 交 `--c6-05` 拒，`--c6-04` 仍收真 `0186`。
  - **进度推进**：C6 14 卡实机收口由 **7/14 → 8/14**（C6-01／02／03／04／05／07／08／09 实机收口，外加 C6-03b 子卡）；display RSC 租约（C6-06）保持未迁，待下阶段按前置顺序推进。

### C6-06 将显示 RSC 访问时钟租约绑定到公共入口

- **目标**：现有 display RSC 操作先通过公共入口取得其访问时钟。
- **前置**：对应 RSC branch 已逐项完成 C6-03；C6-05；域外访问及 corner／CN0 前置已保持。
- **需求与边界**：仅替换该租约调用；display RSC 本体仍由 MDSS 拥有，不在此移动 TCS／IRQ。取得租约前不得访问受门控的 RSC 窗口。
- **本地检验**：无租约／过期租约／父源丢失时无 RSC 访问；原流程无新依赖环。
- **实机检验**：lease Held 在 display TCS 读写之前，释放在原有完成之后；原数据带宽请求仍完成。
- **预期结果**：display RSC 有可供未来 channel 使用的单向依赖接口。
- **失败归属**：C6-06 dependency／lease／access-fence。

#### C6-06 实现、本机验证与 0189 实机收口（2026-12-07）

- **单向依赖接口与公共句柄绑定**：
  - 复用 `SweetClockLeaseDoor` 与 `IOQcomClockProvider` 多消费者组表（零 ABI 变更）：`SweetClockLeaseDoor.h` 新增 `kSweetClockLeaseRscMask=0x381u`、`kSweetClockLeaseRscCount=4u` 与 `kSweetDispClockLocalNonGdscAhb=5u`／`kSweetDispClockLocalRsccAhb=13u`／`kSweetDispClockLocalRsccVsync=14u`；`IOQcomDispCC::ownsHandoffClock()` 现开放全部 10 支已于 C6-03／03b／03c 实机闭环的显示 branch（含 `cc2:0x5` `non_gdsc_ahb`，拒绝未拥有 ID，保持 `writeRegister(`=10、`*(volatile uint32_t *)`=1 零新增写路径）；`IOQcomClockProvider` 对 `"SweetMDSS-RSC"` / `"rsc-*"` 独立输出 `phase=rsc-bind`、`phase=rsc-lease-acquire`、`phase=rsc-lease-release`（资源 `cc2:0x5`，单向依赖 `SweetMDSS -> IOQcomClockProvider -> IOQcomDispCC`，零回调、零 RSC 访问）。
  - `SweetMDSSClock.inc` 新增独立绑定 `fRscClockBinding`（`ensureRscClockBinding()`，绑定 4 支真实 `IOQcomClockHandle`：`cc2:0x5, 0x7, 0xd, 0xe` / `mask=0x381`）与 `rscClockLeaseProviderValid(uint64_t)`；`retainLocalClocks(SweetClockRSC)` 与 `finishLocalClocks` 独家经 `IOQcomClockProvider` 签发/释放 `> 0x10000` token，**零本地 token 回退**；`stopLocalClocks()` 统一解绑释放全部 4 个句柄。
  - **严格 RSC 访问护栏**：`SweetMDSSNoC.inc` 在 `noCClocksReady()` 中强校验 `rscClockLeaseProviderValid(fNoCClockToken)`（失败输出 `gate=clock-provider-lease`），并在 `prepareNoCIRQ()` 首次读 TCS 前加护栏 `noCClocksReady()`；display RSC 本体、TCS 与 INTID161 IRQ 保持由 `SweetMDSS` 拥有不动。
- **本机验证（已通过）**：
  - **端到端宿主测试（ASan/UBSan）**：`tools/tests/test-mh2lm-dispcc-rsc-lease-binding.py`（真实 `IOQcomClockProvider`＋`IOQcomDispCC`＋全部 5 扇真实门＋`SweetMDSS`，零夹具门）：验证 0189 同形自然启动中 `rsc-bind (binding=1, handles=4)` → `rsc-lease-acquire (token=65537)` → `token=65537 state=2 mask=0x381`（Held 瞬间 `rscOpCount()==0`）严格早于 `SWEET MDSS RSC: enter CLK`／TCS 完成／`TCS_USE_OK returned`／`SWEET MDSS NOC: token=1 state=2 ACK mask=0x3e`，静默释放带宽时 `rsc-lease-release (holders=0)` 严格晚于 `TCS_USE_OK returned`；验证缺提供方／撤 DISPCC／伪造非 provider 槽／代次过期（`generation-stale`）／父源丢失（AHB RCG halt、非法 sel、`0x400c` halt）全部零 RSC/TCS/wrapper MMIO 访问；验证部分绑定零句柄泄漏回滚与 `stop()` 归零；全部 28 套时钟／DISPCC／MDSS 宿主回归套件 28/28 全绿。
  - **变异检验**：10/10 独立变异全杀（100%）。
  - **ARM64 交叉编译**：基于 `artifact-0188/buildtree` 八文件交叉编译全 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-06`（隐含 `--c6-03c`）＋`make-c6-06-ring.py`＋`selftest-c6-06-auditor.py`（4/4 实编 C++ 产物行逐字节一致、14 变体 1 正 13 负、与真 `0188` 环双向范围检查）全部 PASS。
- **0189 实机收口证据（2026-12-07）**：
  - 内核 `kernel.development.mh2lm`（`18,242,768 B`，SHA256 `76fa7a18…`，`SHA256SUMS: OK`，构建树全部 88 份 `IOQcom*`/`Sweet*` 源码与 `1855d91` 逐字节一致）；打包脚本 `out-bs/mk16k-0189.sh`（新增 2 条 C6-06 符号门＋9 条字面量门；拿 `0188` 内核负向门禁报缺 `__ZN9SweetMDSS21ensureRscClockBindingEv`；两趟 19 张镜像逐字节一致）；主图 `boot-16k-0189-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `bf005327…`，内嵌 FAT ramdisk 抽回 `kernel.macho` `76fa7a18…` 与 ADT `8d69b945…` 逐字节核对通过）；`fastboot boot` 一次顺利亮屏进桌面，实测亮度调节与完整息屏/唤醒恢复全程无异常。
  - 真环 `logs/sweetlog-0189-0.bin`（SHA256 `5bbe84fa…`，`4,198,400 B`，`total=512070` / `flush_sequence=12` / 未回卷，5,787 行）经全链（含 `--c6-06`）审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0189-c6-06.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=263`、`console_rows.longest=251/254`。
  - **关键实机行序（三组独立公共消费者句柄共存：`RSC binding=1` / `DSI0 binding=2` / `MDP binding=3`）**：
    - 第 2343～2344 行 `IOQcomClockProvider` 与 `SweetMDSS` 成对落地 `phase=rsc-bind result=0 binding=1 generation=2 handles=4 mask=0x381 first-handle=17`；
    - 第 2345～2346 行成对落地 `phase=rsc-lease-acquire role=rsc-access token=65537 holders=1 handles=4`；
    - 第 2353 行落地 `SWEET MDSS CLOCK: token=65537 state=2 mask=0x381 owned=0x80`（**严格早于**第 2354 行 `SWEET MDSS RSC: enter CLK` 首次 display RSC 窗口访问）；
    - 第 2442 行 `SWEET MDSS NOC IRQ: fresh ACTIVE completion` → 第 2482 行 `SWEET MDSS RSC: TCS_USE_OK returned; CLK state retained` → 第 2483 行 `SWEET MDSS NOC: token=1 state=2 ACK mask=0x3e` 原数据带宽请求完整收束；
    - 随后 DSI0（`binding=2`, `first-handle=21`, `managed=65538`, `panel=65539`, `xfer=65541..`）与 MDP（`binding=3`, `first-handle=28`, `mdp-scanout=65540` → OFF `holders=0` → ON `65889`）及第 5662 行 `operation=3 parked=0 data-restored=1 link-rebuilt=1` 全绿，`verdict.disp_rsc_lease_binding.evidence=proven` / `card_evidence=true` / `unexpected=false`。
  - **双向不兜底实测成立**：真 `0189` 交 `--c6-03c` 拒，真 `0188` 交 `--c6-06` 拒，`--c6-03c` 仍收真 `0188`。
  - **边界诚实说明与进度推进**：真机亮屏与息屏/唤醒期间 `managedConfigHeld()` 持续保持 `registerPeak != 0`，故 `65537` 保持持有（`releases=0`, `final_holders=1`），不会在活动配置通道下过早释放；全释放路径（`TCS_USE_OK returned` 后释放 `holders=0`）与全部无租约／伪造／过期／父源丢失零 RSC MMIO 访问护栏均已在宿主 ASan/UBSan 双端测试与 10/10 变异中覆盖。**C6 14 卡主进度由 8/14 → 9/14**（C6-01／02／03／04／05／06／07／08／09 实机收口，外加 C6-03b／C6-03c 子卡）。

### C6-07 转交显示 GDSC 的既有底层操作

- **目标**：显示本地 GDSC 的已有操作改由所属 CC 的电源域接口执行。
- **前置**：C5-01、C6-01；现有 GDSC 写路径和 warm-only 边界明确。
- **需求与边界**：只转交该 GDSC，不搬 PLL／RCG，不新增冷态／真正掉电路径；迁移原有保护与状态，不强制运行未验的 C5-02／03。
- **本地检验**：旧直接写消失；域访问前置和原 MMIO 轨迹一致，未知状态拒绝。
- **实机检验**：原有 warm 生命周期命中新 owner；若自然路径未执行 GDSC 写，仅验绑定，写迁移项保留未覆盖，不能人为掉电补证。
- **预期结果**：既有范围内的域操作归属清楚；无实际写证据时只记绑定／只读通过，写交接仍未验。主动上／下电能力另按 C5 证据登记。
- **失败归属**：C6-07 handoff／domain-operation。

#### C6-07 迁移对象、本机验证与 0184 实机收口（MDSS Core GDSC `0x3000` / `cc2:0x3`，2026-12-06）

- **迁移对象与交接单**：
  - **资源**：MDSS core GDSC（`domain=0`，`GDSCR=0x3000`，`IOQcomDispCC` 侧既有资源 ID `cc2:0x3`）。每次自然暖启动中，`SweetMDSSCore.inc` 均在 `CoreDomain` 对 `0x3000` 写入 1 笔 HLOS 非塌缩持票（`before & ~SW_COLLAPSE`，不新增冷态上电或掉电路径，不强制运行未验的 C5-02/C5-03），因此首次真机启动即可验证自然路径写交接并彻底清零 `SweetMDSSCore.inc` 对 `0x3000` 的直写。
  - **旧方 → 新方**：`SweetMDSSCore.inc`（`corePreflight`/`coreReady`/`beginCoreResources`/`advanceCoreResources`/`CoreDomain`/`CoreDomainWait` 全部 `0x3000` 读写）→ `IOQcomDispCC::queryHandoffDomain()` / `IOQcomDispCC::holdHandoffDomain()`（经单 owner `SweetDispDomainDoor` 发布，唯一写入经 `IOQcomDispCC::writeRegister()` 执行）。`SweetMDSSClock.inc` 早期只读准入检查（早于 `IOQcomDispCC` 启动）保持不动且零写。
  - **在途条件与不可逆边界**：`IOQcomDispCC::start()` 在 `rcg-handoff` 之后、`dispcc phase=register` 之前零写发布 `phase=gdsc-handoff ... domain=0 gdscr=0x3000 mode=warm-hold writes=0`，`stop()` 解映射前持门锁撤回；`holdHandoffDomain()` 严守 warm-only 边界（`allowCold=false` 拒绝断电态 `not-powered-on`）、拒绝 `HW_CONTROL`（`hw-control`）、`SW_OVERRIDE`（`sw-override`）、未拥有 `domain!=0`（`domain-not-owned`）与未映射窗口（`window-absent`），均零写入；`SweetMDSSCore.inc` 彻底移除 `0x3000` 直写与回退写（`fCoreDomainDirectWrites==0`）。
- **本机验证（已通过）**：
  - **端到端宿主测试（ASan/UBSan）**：`tools/tests/test-mh2lm-dispcc-gdsc-handoff.py` ＋ 既有 9 套 DISPCC/MDSS 套件共 10/10 全绿；9/9 独立变异全杀；基于 `artifact-0183/buildtree` 交叉编译 7 份 ARM64 内核文件全部 `rc=0`；`audit-clock-log.py --c6-07` 与 `selftest-c6-07-auditor.py`（3/3 实编 C++ 产物行逐字节一致、18 变体、与真 0183 环双向范围检查）及 `c6-09`/`c6-08`/`c6-03`/`c5-12` 回归全绿。
- **0184 实机收口证据（2026-12-06）**：
  - 内核 `kernel.development.mh2lm`（`18,223,392 B`，SHA256 `b5324f1a…`，`SHA256SUMS: OK`，构建树全部 20 份源码与 `4f30aef` 逐字节一致）；打包脚本 `out-bs/mk16k-0184.sh`（新增 12 条 C6-07 符号门＋13 条字面量门；拿 `0183` 内核负向门禁报缺 `__Z22sweet_disp_domain_doorv`；两趟 19 张镜像逐字节一致）；主图 `boot-16k-0184-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `b1e616fb…`，FAT 抽回 `kernel.macho`/`kernel.macho.adt` 逐字节核对通过）；`fastboot boot` 一次顺利亮屏进桌面、触摸与显示正常。
  - 真环 `logs/sweetlog-0184-0.bin`（SHA256 `3fdc5584…`，`4,198,400 B`，`total=348179` / `flush_sequence=8` / 未回卷，4,103 行）经十九旗标链（含 `--c6-07`）审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0184-c6-07.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=215`（较 0183 净增本卡 2 行）、`console_rows.longest=251/254`。
  - **关键实机行序**：第 203～207 行 `IOQcomDispCC` 依次零写发布 `branch-handoff` → `pll-handoff` → `rcg-handoff` → `gdsc-handoff`（`domain=0 gdscr=0x3000 mode=warm-hold writes=0`）→ `dispcc phase=register clocks=2 writes=0`；第 539 行 `diag-done writes=16` 不变；第 2390～2391 行自然暖启动命中 `IOQcomDispCC`：`phase=gdsc-hold domain=0 gdscr=0x3000 cold=0 before=0xf822f000 want=0xf822f000 stores=1 writes=1` → `SWEET MDSS CORE: gdsc-handoff domain=0 owner=IOQcomDispCC cold=0 before=0xf822f000 want=0xf822f000 after=0xf822f000 direct-writes=0 owner-writes=1`；随后串联 C6-08 `PLL1`（第 2403～2408 行 `writes=13/14/16`, `direct-writes=0`）→ C6-09 `AHB RCG`（第 2409～2412 行 `writes=17/18`, `direct-writes=0`）→ 第 2414 行 `CoreReady` → C6-03 `branch=7`（第 2419～2420 行 `writes=19`, `direct-writes=0`）；四卡均获 `evidence=proven` / `card_evidence=true` / `unexpected=false`。
  - **双向不兜底实测成立**：真 `0184` 交 `--c6-09` 拒（报含 C6-07 行），真 `0183` 交 `--c6-07` 报 `predates C6-07`，`--c6-09` 仍收真 `0183`。
  - **边界诚实说明**：本卡仅转交暖启动 HLOS 持票（`warm-hold`，`cold=0`）与 `GDSCR` 状态查询，全内核 `0x3000` 写入已收归 `IOQcomDispCC` 唯一写者；不声称冷态上电（C5-02）或掉电塌缩（C5-03）已在真机执行，这两项仍待未来息屏休眠/停显路径解锁；`SW_COLLAPSE` 清除保留高 31 位、缺 owner / 中途撤门零回退与 `HW_CONTROL`/`SW_OVERRIDE`/暖态断电拒绝均已在宿主 ASan/UBSan 测试与 9/9 变异中覆盖。

### C6-08 转交一颗显示 PLL 的既有操作

- **目标**：一颗已用显示 core PLL 的已有控制归属 DISPCC。
- **前置**：C6-01、该 PLL 所有权及依赖已明确。
- **需求与边界**：一次只迁一颗 PLL，复用原算法和参数；不涉及 DSI PHY PLL。第二颗另建 C6-08b，不同时新增频点。
- **本地检验**：旧写路径移除；warm 保留、cold 准入及错误轨迹与原实现一致。
- **实机检验**：该 PLL 原有自然查询／操作命中新 owner，不能仅因另一颗 PLL 锁定而通过；无主动操作则分别标“只读已验／写未验”。
- **预期结果**：有实际操作证据时登记该 PLL 的写交接通过；只有查询时保留写未验，不能判整卡实机完成。live retune 仍未授权。
- **失败归属**：C6-08/<PLL-ID> handoff／PLL-phase。

#### C6-08 迁移对象、本机验证与 0181 实机收口（`disp_cc_pll1` / `0x1000`，2026-12-06）

- **迁移对象与交接单**：
  - **资源**：`disp_cc_pll1`（`pll=1`，基址 `0x1000`，`IOQcomDispCC` 侧资源 ID `cc2:0x4`，SM8150-v2 Trion PLL 600 MHz：`L=0x1f`, `CAL_L=0x44`, `ALPHA=0x4000`）。0180 实机环第 2423 行已证 `inherited-mask=0x1`（仅 `PLL0` 继承自 ABL，每次自然开机都由显示侧真实执行 `PLL1` 的全部 15 笔配置／启动／输出写入），因此迁往 `IOQcomDispCC` 可在首次真机启动直接验证自然路径写交接；`PLL0`（`0x0000`）保持不动留待后续 `C6-08b`，不涉及 DSI PHY PLL，不新增频点。
  - **旧方 → 新方**：`SweetMDSSCore.inc`（`CorePLLConfig`/`CorePLLRun`/`CorePLLLock`/`CorePLLOut`/`CorePLLGlobal` 及 `corePLLReady(1)`/`corePLLAdmissible(1)`）→ `IOQcomDispCC::queryHandoffPll()` / `IOQcomDispCC::stepHandoffPll()`（经单 owner `SweetDispPllDoor` 发布，所有 15 笔写统一通过 `IOQcomDispCC::writeRegister()` 唯一写辅助执行，不写 v1 `TEST_CTL_HI`）。
  - **在途条件与不可逆边界**：`IOQcomDispCC::start()` 在 `branch-handoff` 之后、`dispcc phase=register` 之前零写发布 `phase=pll-handoff ... pll=1 base=0x1000 target-hz=600000000 writes=0`，`stop()` 解映射前持门锁撤回；`IOQcomDispCC` 自身在 `config cursor=0` 拦截运行态（`already-running`）、FSM 控制（`fsm-controlled`）与半启动态（`partial-state`），在 `out`/`global` 拦截未锁定（`not-locked`），绝不对 live PLL 做 retune；`SweetMDSSCore.inc` 中 `fCorePLL==kSweetDispPll1` 彻底消除 `dp_wr`，缺 owner 或中途撤门零回退直接失败（`fCorePllDirectWrites[1]==0`）。
- **本机验证（已通过）**：
  - **端到端宿主测试（ASan/UBSan）**：`tools/tests/test-mh2lm-dispcc-pll-handoff.py`（真实 `IOQcomClockProvider`＋`IOQcomDispCC`＋`SweetDispBranchDoor`＋`SweetDispPllDoor`＋`SweetMDSS`/`SweetMDSSCore.inc` 同编）：验证 0180/0181 同形自然启动 15 笔 `PLL1` 写＋第 16 笔 `branch=7` 写全走 `IOQcomDispCC::writeRegister()`（`fCorePllDirectWrites[1]==0`、`fClockDirectWrites[7]==0`、`SweetScanoutActive`、零 v1 `TEST_CTL_HI` 写）、warm 继承零写查询、单 owner 互斥与 `stop()` 先于 `free()` 撤门、启动前缺 owner 与中途撤门零回退、live/FSM/partial/not-locked/未发布 `PLL0`/未映射拒绝、锁定超时及 ≤254 B 日志预算；既有 8 套 DISPCC/MDSS 回归套件（含 C6-03、C5-07、display-core）共 9/9 全绿。
  - **变异检验**：9/9 独立变异全杀（100%）。
  - **ARM64 交叉编译**：基于 `artifact-0180/buildtree` 真 XNU 环境编译 `SweetDispPllDoor.cpp`（3,584 B / 25 符号）、`SweetDispBranchDoor.cpp`（3,080 B / 24 符号）、`IOQcomDispCC.cpp`（62,360 B / 528 符号）、`SweetMDSS.cpp`（312,912 B / 1,581 符号）、`IOQcomClock.cpp`（199,704 B / 991 符号）全部 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-08` ＋ `make-c6-08-ring.py` ＋ `selftest-c6-08-auditor.py`（5/5 实编 C++ 产物行逐字节一致、16 合成环变体 1 正 15 负、与真 0180 环双向范围检查，并跨卡对账 C6-03 `branch=7` 累计 `writes=16`）全绿。
- **0181 实机收口证据（2026-12-06）**：
  - 内核 `kernel.development.mh2lm`（`18,221,512 B`，SHA256 `f13b437b…`，`SHA256SUMS: OK`，构建树全部 16 份源码与 `b7e5e1a` 逐字节一致）；打包脚本 `out-bs/mk16k-0181.sh`（新增 12 条 C6-08 符号门＋14 条字面量门；拿 `0180` 内核负向门禁报缺 `__Z19sweet_disp_pll_doorv`；两趟 19 张镜像逐字节一致）；主图 `boot-16k-0181-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `73260884…`，FAT 抽回 `kernel.macho`/`kernel.macho.adt` 逐字节核对通过）；`fastboot boot` 一次进桌面，显示、触摸正常。
  - 真环 `logs/sweetlog-0181-0.bin`（SHA256 `43643ab2…`，`4,198,400 B`，`total=356901` / `flush_sequence=9` / 未回卷，4,253 行）经十七旗标链（含 `--c6-08`）审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0181-c6-08.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=210`（较 0180 净增本卡 4 行）、`console_rows.longest=251/254`。
  - **关键实机行序**：第 198 行 `IOQcomDispCC` 零写发布单写者门 `planID=C6 resource=cc2:0x4 owner=dispcc phase=pll-handoff result=0 pll=1 base=0x1000 target-hz=600000000 writes=0`（位于第 197 行 `branch-handoff` 与第 199 行 `dispcc phase=register clocks=2 writes=0` 之间）；第 537 行 `diag-done writes=16` 不变；第 2405／2407／2409 行自然显示 core 初始化依次命中 `IOQcomDispCC`：`phase=pll-config steps=12 l=0x1f cal=0x44 alpha=0x4000 writes=12` → `phase=pll-run opmode=0x1 stores=1 writes=13` → `phase=pll-enable mode=0xd0800005 user=0x7 opmode=0x1 stores=2 writes=15`；第 2410 行 `SWEET MDSS CORE: pll-handoff pll=1 owner=IOQcomDispCC inherited=0 steps=15 direct-writes=0 owner-writes=15 mode=0xd0800005`（旧 writer 计数为 `0`）；第 2413 行 `SWEET MDSS CORE: profile2 GDSC held, PLL0=1380MHz PLL1=600MHz inherited-mask=0x1 AHB=75MHz MDP=460MHz cold=0`；随后第 2418～2419 行 C6-03 `branch=7` 接续同一 `IOQcomDispCC::fWrites` 从 15→16（`writes=16`, `direct-writes=0`, `owner-writes=16`），`disp_pll_handoff` 与 `disp_branch_handoff` 均获 `evidence=proven` / `card_evidence=true` / `unexpected=false`。
  - **双向不兜底实测成立**：真 `0181` 交 `--c6-03` 拒（报含 C6-08 行），真 `0180` 交 `--c6-08` 报 `predates C6-08`，`--c6-03` 仍收真 `0180`。
  - **边界诚实说明**：本卡仅迁移 `disp_cc_pll1`（`pll=1`）；`PLL0`（`0x0000`）仍由 `SweetMDSSCore.inc` 保留待 `C6-08b`，不涉及 DSI PHY PLL，live retune 仍未授权；warm 继承零写查询、缺 owner 零回退与 live/FSM/partial/not-locked 拒绝均已在宿主 ASan/UBSan 双端测试与 9/9 变异中覆盖。

### C6-09 转交一个显示 RCG 的既有操作

- **目标**：一个原有显示 core root 的配置操作归属 DISPCC。
- **前置**：对应 parent PLL／固定源已稳定；C6-01。
- **需求与边界**：一次一个 root；保持原 parent-map、rate 和 update 流程，不增加 M/N/D 或新的 parent。额外 root 另建实例卡。
- **本地检验**：原始操作轨迹一致、旧写移除、错误 parent 拒绝。
- **实机检验**：该 root 配置／update 的自然路径命中并完成，实际 CFG 可解码；无触发时保留写未验。
- **预期结果**：该 root 的实际写入与 update 证据成立才登记写交接通过；只有查询时仍保留写未验。
- **失败归属**：C6-09/<root-ID> handoff／program／update。

#### C6-09 迁移对象、0182 硬件语义修正与 0183 实机收口（`disp_cc_mdss_ahb_clk_src` / `0x22bc`・`0x22c0`，2026-12-06）

- **迁移对象与交接单**：
  - **资源**：`disp_cc_mdss_ahb_clk_src`（`root=0`，`CMD_RCGR=0x22bc`、`CFG_RCGR=0x22c0`，`IOQcomDispCC` 侧资源 ID `cc2:0x6`）。紧随 C6-08 已收口的 `disp_cc_pll1`（600 MHz），每次自然开机都在 `CoreRoot`/`CoreRootUpdate`/`CoreRootWait` 真实写入 `CFG=(before & ~0x10371f) | 0x40f`（`sel=4` `PLL1_OUT_MAIN`, `div=15` ⇒ `75 MHz`）与 `CMD|=1`（共 2 笔写），因此首次真机启动即可验证自然路径写交接；`MDP RCG`（`root=1`，`0x20c8`/`0x20cc`）保留在 `SweetMDSSCore.inc` 待后续 `C6-09b`，不新增 M/N/D 或新 parent。
  - **旧方 → 新方**：`SweetMDSSCore.inc`（`corePLLAdmissible`/`corePreflight`/`coreReady`/`CoreRoot`/`CoreRootUpdate`/`CoreRootWait`/`CoreBranches` 对 `0x22bc`/`0x22c0` 的全部读写）→ `IOQcomDispCC::queryHandoffRcg()` / `IOQcomDispCC::stepHandoffRcg()`（经单 owner `SweetDispRcgDoor` 发布，两笔写统一通过 `IOQcomDispCC::writeRegister()` 唯一写辅助执行）。
  - **在途条件与不可逆边界**：`IOQcomDispCC::start()` 在 `pll-handoff` 之后、`dispcc phase=register` 之前零写发布 `phase=rcg-handoff ... root=0 cmd=0x22bc cfg=0x22c0 target-hz=75000000 writes=0`，`stop()` 解映射前持门锁撤回；`IOQcomDispCC` 仅接受已核实父源（`sel=0` XO 19.2 MHz、`sel=4` PLL1_MAIN 75 MHz），拒绝越界父源（`parent-not-allowed`）、未支持频点（`rate-unsupported`）、未就绪 `PLL1`（`parent-not-ready`）、在途更新（`update-pending`）、未拥有 `root=1`（`root-not-owned`）与未映射窗口（`window-absent`），均零写入；`SweetMDSSCore.inc` 对 `fCoreRoot==kSweetDispRcgAhb` 彻底移除 `dp_wr` 与回退写（`fCoreRootDirectWrites[0]==0`）。
- **0182 实机暴露并修复的真实 SM8150 硬件语义（`CMD_DIRTY_CFG = 0x10`，`a856245`）**：
  - 0182 真机启动（`logs/sweetlog-0182-0.bin`）已证清 `rcg-handoff`（第 209 行零写发布）、C6-08 `PLL1` 15 写（第 2420～2425 行）与 C6-09 `rcg-program`（第 2426 行 `before=0x1 want=0x40f writes=16`、第 2427 行 `got=0x40f mismatch=0`）均准确命中 `IOQcomDispCC`；但在第 2428 行 `rcg-update` 观测到 SM8150 硬件在 `CFG_RCGR (0x22c0)` 写入后自动置位 `CMD_RCGR` bit 4（`CMD_DIRTY_CFG = 0x10`），而初版 `stepHandoffRcg()` 误沿用 `Program` 前置掩码 `0xf1u` 把正常的 `cmd=0x10` 拒成 `update-pending`，触发零回退保护中止显示接管（无 panic、无直写回退）。
  - 修复：`kSweetDispRcgStepUpdate` 改为仅拒绝在途 `CMD_UPDATE`（bit 0）及非法 M/N/D dirty 位（bits 7:5，即 `before & 0xe1u`），放行正常的 `CMD_DIRTY_CFG (0x10)` 经 `want = before | 1`（`0x11`）触发更新并由 `CoreRootWait` 等待 `0xf1u` 清零；同步将 `CMD_DIRTY_CFG (0x10)` 硬件语义建入宿主夹具 `test-mh2lm-dispcc-rcg-handoff.py`（9/9 套件全绿、10/10 变异全杀含 `M10_reject_dirty_cfg_in_update`）与审计器 `--c6-09`（19 变体，且确认拒绝失败的 `0182` 环）。
- **0183 实机收口证据（2026-12-06）**：
  - 内核 `kernel.development.mh2lm`（`18,222,440 B`，SHA256 `f666d75e…`，`SHA256SUMS: OK`，构建树全部 18 份源码与 `4ed74ad` 逐字节一致）；打包脚本 `out-bs/mk16k-0183.sh`（延续 0182 的 12 条 C6-09 符号门＋16 条字面量门；0182 已拿 `0181` 内核负向门禁报缺 `__Z19sweet_disp_rcg_doorv`；两趟 19 张镜像逐字节一致）；主图 `boot-16k-0183-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `0ce7de1f…`，FAT 抽回 `kernel.macho`/`kernel.macho.adt` 逐字节核对通过）；`fastboot boot` 一次顺利亮屏进桌面、触摸与显示正常。
  - 真环 `logs/sweetlog-0183-0.bin`（SHA256 `4916f61f…`，`4,198,400 B`，`total=355371` / `flush_sequence=9` / 未回卷，4,167 行）经十八旗标链（含 `--c6-09`）审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0183-c6-09.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=213`（较 0181 净增本卡 3 行）、`console_rows.longest=251/254`。
  - **关键实机行序**：第 207～210 行 `IOQcomDispCC` 依次零写发布 `branch-handoff` → `pll-handoff` → `rcg-handoff`（`root=0 cmd=0x22bc cfg=0x22c0 target-hz=75000000 writes=0`）→ `dispcc phase=register clocks=2 writes=0`；第 538 行 `diag-done writes=16` 不变；第 2372～2377 行 C6-08 `PLL1` 15 写落地（`mode=0xd0800005`, `direct-writes=0`, `owner-writes=15`）；第 2378／2380／2381 行自然显示 core 初始化依次命中 `IOQcomDispCC`：`phase=rcg-program root=0 cfg-off=0x22c0 before=0x1 want=0x40f sel=4 div=15 hz=75000000 stores=1 writes=16` → `phase=rcg-update root=0 cmd-off=0x22bc before=0x10 want=0x11 stores=1 writes=17` → `SWEET MDSS CORE: rcg-handoff root=0 owner=IOQcomDispCC cmd=0 cfg=0x40f sel=4 div=15 hz=75000000 direct-writes=0 owner-writes=17`；第 2383 行 `CoreReady`；随后第 2388～2389 行 C6-03 `branch=7` 接续同一 `IOQcomDispCC::fWrites` 从 17→18（`writes=18`, `direct-writes=0`, `owner-writes=18`）；`disp_pll_handoff`、`disp_rcg_handoff` 与 `disp_branch_handoff` 三卡均获 `evidence=proven` / `card_evidence=true` / `unexpected=false`。
  - **双向不兜底实测成立**：真 `0183` 交 `--c6-08` 拒（报含 C6-09 行），真 `0181` 交 `--c6-09` 报 `predates C6-09`，`--c6-08` 仍收真 `0181`，失败的真 `0182` 交 `--c6-09` 拒。
  - **边界诚实说明**：本卡仅迁移 `disp_cc_mdss_ahb_clk_src`（`root=0`）；`MDP RCG`（`root=1`, `0x20c8`/`0x20cc`）由下方实例卡 `C6-09b` 承接，不新增 M/N/D 或新 parent；`~0x10371f` 保留位、XO 19.2 MHz 频点、缺 owner / 中途撤门零回退与全拒绝矩阵均已在宿主 ASan/UBSan 双端测试与 10/10 变异中覆盖。

#### C6-09b 实例卡：`disp_cc_mdss_mdp_clk_src` 单 writer 迁移（`root=1` / `0x20c8`・`0x20cc` / `cc2:0x2` / 460 MHz，已于 0190 实机收口，2026-12-07）

- **迁移对象与交接单**：
  - **资源**：`disp_cc_mdss_mdp_clk_src`（`root=1`，`CMD_RCGR=0x20c8`、`CFG_RCGR=0x20cc`，`IOQcomDispCC` 侧资源 ID `cc2:0x2`）。自然启动时 ABL 保持 `PLL0` 1380 MHz 锁定且 `CFG_RCGR=0x100107`（345 MHz），显示 core 初始化每次都通过 `CoreRoot`/`CoreRootUpdate`/`CoreRootWait` 写入 `CFG=(before & ~0x10371f) | 0x100105`（`sel=1` `PLL0_OUT_MAIN`, `div=5`, `HW_CLK_CTRL_MODE=0x100000` ⇒ `460 MHz`）与 `CMD|=1`（2 笔写），为 `C6-10` 补齐最后一条未迁移的 core RCG 写路径；不新增 M/N/D 或新 parent。
  - **旧方 → 新方**：`SweetMDSSCore.inc`（`corePLLAdmissible`/`corePreflight`/`coreReady`/`CoreRoot`/`CoreRootUpdate`/`CoreRootWait`/`CoreBranches` 对 `0x20c8`/`0x20cc` 的全部直接读写）→ `IOQcomDispCC::queryHandoffRcg(1, ...)` / `IOQcomDispCC::stepHandoffRcg(1, ...)`（复用既有单 owner `SweetDispRcgDoor`，两笔写统一经 `IOQcomDispCC::writeRegister()` 唯一写辅助执行，保持全文件 `writeRegister(`=10 / `*(volatile uint32_t *)`=1 不变）。
  - **在途条件与不可逆边界**：`IOQcomDispCC::publishRcgHandoff()` 在 `phase=rcg-handoff` 之后、`dispcc phase=register` 之前零写发布 `phase=mdp-rcg-handoff result=0 root=1 cmd=0x20c8 cfg=0x20cc target-hz=460000000 writes=0`；`IOQcomDispCC::dispPll0Ready()` 经 `readRegister()` 核验 `PLL0`（`0x0000..0x0040`：`LOCK_DET`、无 FSM、`(mode&5)==5`、`opmode==1`、`userCtl&1`、`L==0x47`、`alpha==0xe000` ⇒ `1380 MHz`）；`stepHandoffRcg(1, ...)` 仅放行已核实父源（`sel=0` XO 19.2 MHz `0x100000`、`sel=1` PLL0_MAIN 460 MHz `0x100105`），保留 `~0x10371f` 位、在 `Update` 延续 `before & 0xe1u` 放行 SM8150 `CMD_DIRTY_CFG=0x10`，拒绝越界父源（含 AHB 的 `sel=4`）、未支持频点、未就绪 `PLL0`、在途更新、未拥有 `root>=2` 与未映射窗口（均零写入）；`SweetMDSSCore.inc` 彻底清零所有直接 `0x20c8`/`0x20cc` 读写与回退写（`fCoreRootDirectWrites[1]==0`），累计 `IOQcomDispCC::fWrites` 串联 `GDSC (1) → PLL1 (2..16) → AHB RCG (17..18) → MDP RCG (19..20) → branch=7 (21) → DSI0 warm rebuild (22..27)`。
- **本机验证（已通过）**：
  - **端到端宿主测试（ASan/UBSan）**：`tools/tests/test-mh2lm-dispcc-mdp-rcg-handoff.py` ＋ 15 套既有 DISPCC/显示回归套件（16/16 全绿），验证 0190 同形自然启动 `writes=19/20` → `branch=7 (21)` → `SweetScanoutActive`（零直写）、`~0x10371f` 保留位与 `HW_CLK_CTRL_MODE`（460 MHz / 19.2 MHz）、`Program`/`Update`/`Wait` 三阶段中途撤门零回退、完整拒绝矩阵及 `CoreRootWait` 超时，全环日志行 ≤ 254 B。
  - **变异检验**：10/10 独立变异全杀（100%）。
  - **ARM64 交叉编译**：基于 `artifact-0189/buildtree` 真 XNU 环境编译 8 个显示/时钟内核目标文件全部 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-09b` ＋ `make-c6-09b-ring.py` ＋ `selftest-c6-09b-auditor.py`（4/4 实编 C++ 产物行逐字节一致且零归一化、20 个合成环变体 1 正 19 负、与真 `0189` 环双向范围检查）全绿。
- **0190 实机收口证据（2026-12-07）**：
  - 内核 `kernel.development.mh2lm`（`18,259,296 B`，SHA256 `93287f63…`，`SHA256SUMS: OK`，构建树全部 115/115 份 `IOQcom*`/`Sweet*` 源码与 `900a38f` 逐字节一致）；打包脚本 `out-bs/mk16k-0190.sh`（新增 `__ZN12IOQcomDispCC13dispPll0ReadyEPy` 符号门＋6 条 C6-09b 字面量门，拿 `0189` 内核负向门禁精确拒收，两趟 19 张镜像逐字节一致）；主图 `boot-16k-0190-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `0a6a130e…`，内嵌 FAT ramdisk 抽回 `kernel.macho` 逐字节一致、`kernel.macho.adt` `24,652 B`）；`fastboot boot` 一次亮屏进桌面，显示、触摸、亮度调节与完整息屏→唤醒恢复全部无异常。
  - 真环 `logs/sweetlog-0190-0.bin`（SHA256 `96977128…`，`4,198,400 B`，`total=511109` / `flush_sequence=10` / 未回卷，5,735 行）经 `--c6-09b` 全链审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0190-c6-09b.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=266`（较 0189 净增本卡 3 行）、`console_rows.longest=251/254`。
  - **关键实机行序**：第 224 行零写发布 `phase=mdp-rcg-handoff root=1 cmd=0x20c8 cfg=0x20cc target-hz=460000000 writes=0`（严格位于第 223 行 `rcg-handoff` 与第 226 行 `dispcc phase=register` 之间）；自然启动串联第 2410～2411 行 GDSC（`writes=1`）→ 第 2423～2428 行 PLL1（`writes=16`）→ 第 2429～2432 行 AHB RCG（`writes=18`）→ **第 2433 行 `mdp-rcg-program`（`before=0x100107 want=0x100105 sel=1 div=5 hz=460000000 writes=19`）→ 第 2435 行 `mdp-rcg-update`（`before=0x10 want=0x11 writes=20`）→ 第 2436 行 `SWEET MDSS CORE: mdp-rcg-handoff`（`cmd=0 cfg=0x100105 sel=1 div=5 hz=460000000 direct-writes=0 owner-writes=20`）** → 第 2437 行 `CoreReady` → 第 2447～2448 行 `branch=7`（`writes=21`, `direct-writes=0`）→ 第 2610～2867 行 DSI0 warm rebuild（`writes=22..27`）及息屏/亮屏 `branch=3` `esc0`，RSC（`binding=1 token=65537`）、DSI0（`binding=2`）、MDP（`binding=3`, `65540`→OFF `0`→ON `65734`）与第 5563 行 `operation=3` 全部 `evidence=proven` / `card_evidence=true` / `unexpected=false`。
  - **双向不兜底实测成立**：真 `0190` 交 `--c6-06` 拒（报含 C6-09b 行），真 `0189` 交 `--c6-09b` 报 `predates C6-09b`，`--c6-06` 仍收真 `0189`。
  - **进度说明**：本实例卡实机闭环（C6 主进度保持 **9/14**），`SweetMDSSCore.inc` 全部自然写路径（GDSC `0x3000` / PLL1 `0x1000` / AHB RCG `0x22bc/0x22c0` / MDP RCG `0x20c8/0x20cc` / branches `0..9`）已全部单写者归口 `IOQcomDispCC`，现直接具备进入 **C6-10** 的完整前置条件。

### C6-10 将现有 core 资源协调改用公共句柄

- **目标**：原 MDSS core 流程只通过已迁移的 clock／domain 接口操作资源。
- **前置**：其实际会执行的 C6-07／08／09 写操作均已有对应实例的写交接实机通过证据；只用查询的路径可依只读证据推进，未验写操作必须保持禁用。原 corner 客户端可用。
- **需求与边界**：只替换 core 调用和异步完成衔接，原 core profile／时序／允许范围不变；不顺带实现 PD4 状态丢失恢复。
- **本地检验**：原 core 回归与部分失败／停止路径，跨 provider gate 不反向等待；无遗漏直写。
- **实机检验**：原 warm core 到 Ready 的事件链逐步对应公共 token，显示最终 complete；不能以 core Ready 代替最终消费者成功。
- **预期结果**：原 core 协调层保留，硬件操作经公共资源接口完成。
- **失败归属**：C6-10 orchestration／dependency-wait／core-ready。

#### C6-10 实机收口（0191，C6 实机进度推进至 10/14，2026-12-07）

- **协调边界与零直写收口**：
  - **公共句柄绑定与协调 token**：复用单 owner `SweetClockLeaseDoor`（零 ABI 变更）与 `IOQcomClockProvider` 多消费者组表（容量扩至 `kIOQcomConsumerGroupMax=6` / `kIOQcomConsumerLeaseMax=12`）；`IOQcomDispCC::ownsHandoffClock()` 放行全部 14 项已迁移 DISPCC 资源（10 支显示 branch ＋ GDSC `cc2:0x3` ＋ PLL1 `cc2:0x4` ＋ AHB RCG `cc2:0x6` ＋ MDP RCG `cc2:0x2`，零 MMIO，保持 `writeRegister(`=10 / `*(volatile uint32_t *)`=1）；`SweetMDSSCore.inc` 在 `beginCoreResources()` 中通过 `ensureCoreCoordBinding()` 向 `IOQcomClockProvider` 绑定 `"SweetMDSS-Core"`（6 支真实 `IOQcomClockHandle`：`cc2:0x3/0x4/0x6/0x2/0x7/0x1`，`mask=0x3f`）并签发公共协调 token（`role="core-warm"`/`"core-cold"`，`token > 0x10000`，零本地回退）；`advanceCoreResources()` 每步与 `coreReady()` 均以无反向等待的锁内 `coreCoordLeaseValid()` 护栏校验证书，`finishCoreResources()` 在成功时输出 `core-coord op=ready`（显式与下游 RSC/DSI0/MDP 最终完成区分）、失败或 `stopCoreResources()` 时释放 token 并解绑句柄。
  - **零残留直写与未验写禁用**：`SweetDispPllDoor.h` 与 `IOQcomDispCC::queryHandoffPll()` 支持 `PLL0`（`pll=0`, `0x0000..0x0040`）只读查询（`admissible=false`, `detail=ready-readonly/write-unverified`），`stepHandoffPll(0)` 与 `SweetMDSSCore.inc` 中未验的 `PLL0` 写路径保持禁用并彻底删除所有 `dp_wr`（`SweetMDSSCore.inc` 全文 `dp_wr(` 计数 = **0**）；`SweetDispBranchDoor.{h,cpp}` 新增 `sweet_disp_branch_door_query()`（`IOQcomDispCC::queryHandoffBranch()`），`coreReady()` 与 `CoreBranches` 改为独家经门查询 `0x2080`/`0x200c`，消除全部已迁移 core 资源的直接 `dp_rd`。
- **本机验证（已通过）**：
  - **端到端宿主测试（ASan/UBSan）**：`tools/tests/test-mh2lm-dispcc-core-coordination.py`（真实 `IOQcomClockProvider`＋`IOQcomDispCC`＋5 扇真实门＋`SweetMDSS`，零夹具门）＋15 套既有 DISPCC/core/clock 回归套件（16/16 全绿），覆盖自然暖启动 `binding=1`/`6 handles`/`token=65537` → `GDSC (1) → PLL0(RO) → PLL1 (16) → AHB RCG (18) → MDP RCG (20)` → `core-coord op=ready` → `CoreReady`（严格早于 `SweetScanoutActive`）、`PLL0` 只读查询与冷写零写入拒绝、`queryHandoffBranch` 只读与拒绝矩阵、缺 provider / 中途撤 DISPCC / 中途撤 lease 门 / `stopCoreResources()` 零回退与零泄漏。
  - **变异检验**：10/10 独立变异全杀（100%）。
  - **ARM64 交叉编译**：基于 `artifact-0190/buildtree` 真 XNU 环境编译 8 个显示/时钟内核目标文件全部 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-10` ＋ `make-c6-10-ring.py` ＋ `selftest-c6-10-auditor.py`（5/5 实编 C++ 产物行逐字节一致、15 合成环变体 1 正 14 负、与真 `0190` 环双向范围检查）及 `c6-09b`/`c6-06` 回归自检全绿。
- **0191 实机收口证据（2026-12-07）**：
  - 内核 `kernel.development.mh2lm`（`18,259,600 B`，SHA256 `c6d2f35e…`，`SHA256SUMS: OK`，构建树全部 115/115 份 `IOQcom*`/`Sweet*` 源码与 `d7ee2fc` 逐字节一致）；打包脚本 `out-bs/mk16k-0191.sh`（新增 5 条 C6-10 符号门＋7 条字面量门，拿 `0190` 内核负向门禁报缺 `__Z28sweet_disp_branch_door_queryjP20SweetDispBranchQuery`，两趟 19 张镜像逐字节一致）；主图 `boot-16k-0191-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `c285dabd…`，内嵌 FAT ramdisk 抽回 `kernel.macho` 逐字节一致、`kernel.macho.adt` `24,652 B`）；`fastboot boot` 一次亮屏进桌面，显示、触摸、亮度调节与完整息屏→唤醒恢复全部无异常。
  - 真环 `logs/sweetlog-0191-0.bin`（SHA256 `4c6a7f6f…`，`4,198,400 B`，`total=956184` / `flush_sequence=10` / 未回卷，10,286 行）经 `--c6-10` 全链审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0191-c6-10.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=268`（较 0190 净增本卡 2 行）、`console_rows.longest=251/254`。
  - **关键实机行序（四组独立消费者句柄同存，全程零直写）**：第 2367～2370 行 `SweetMDSS-Core` 绑定 `binding=1 generation=3 handles=6 mask=0x3f first-handle=17` 并签发公共协调 token `core-warm=65537` → 第 2377～2378 行 GDSC（`writes=1`）→ 第 2390～2395 行 PLL0 只读查询＋PLL1（`writes=16`）→ 第 2396～2399 行 AHB RCG（`writes=18`）→ 第 2401～2404 行 MDP RCG（`writes=20`）→ 第 2406 行 `core-coord op=ready token=65537 binding=1 handles=6 direct-writes=0 owner-writes=20` → 第 2407 行 `CoreReady`；随后严格下游串联 RSC（`binding=2 handles=4 first-handle=23 token=65538` → `branch=7 writes=21` → Held 2424 < RSC 2425 → TCS IRQ 2513 → NOC ACK 2554）、DSI0（`binding=3 handles=7 first-handle=27 managed=65539`）与 MDP（`binding=4 handles=7 first-handle=34 scanout=65541`）直至第 5949 行完整息屏→亮屏 `operation=3 data-restored=1 link-rebuilt=1 own-rails=0xf`，全卡均获 `evidence=proven` / `card_evidence=true` / `unexpected=false`。
  - **双向不兜底实测成立**：真 `0191` 交 `--c6-09b` 拒（报含 C6-10 行），真 `0190` 交 `--c6-10` 报 `predates C6-10`，`--c6-09b` 仍收真 `0190`。
  - **进度更新**：**C6-10 正式实机收口，C6 主进度推进至 10/14**；剩余 4 张卡均为 display RSC channel 路线（`C6-11 → C6-12 → C6-13 → C6-14`）。

### C6-11 建立 display RSC 的只读 channel 实例

- **目标**：公共 channel 可以识别 display DRV 的独立布局和依赖。
- **前置**：C3-01 的实例模型、C6-06、C0-02。
- **需求与边界**：只读 DRV／TCS 描述并保存 IRQ 资源；与 apps 不同的分组／DRV ID／IRQ 保持独立。MDSS 仍唯一写入；读取前需真实租约。
- **本地检验**：两通道身份不混、缺 lease 无 MMIO、布局错误拒绝。
- **实机检验**：取得 lease 后读到本通道配置，apps 与 display 记录可区分；旧 display 请求照常完成。
- **预期结果**：第二个实例可建立，尚未拥有其 IRQ／TCS。
- **失败归属**：C6-11 identity／lease／layout。

#### C6-11 实机收口（0192，C6 实机进度推进至 11/14，2026-12-07）

- **第二独立只读实例架构**：
  - **ADT 与匹配入口**：`tools/mk-mh2lm-mdss-adt.py` 新增 `--display-rsc-channel`（需 `--display-noc`），派生独立节点 `arm-io/display-rsc-channel`（`compatible="sweet,display-rsc-channel"`、`reg=NOC_WINDOWS` `0x0af20000/0x1c00` + `0x0af21c00/0x3000` + `0x0af30000/0x3fd4`、无 GIC 窗口、`sweet,rsc-abi=1`、`sweet,rsc-role=1`、`sweet,rsc-drv-id=0`、`sweet,rsc-irq-abi=1`、`sweet,rsc-intid=161`）；`iokit/KernelConfigTables.cpp` 新增 `'IONameMatch' = 'sweet,display-rsc-channel'` 匹配同一公共类 `IOQcomRSCChannel`，与既有 apps 实例（`DRV2` / `INTID 37` / `SWEET RSC:`）完全独立并存。
  - **零启动 MMIO ＋ 严格租约门控 ＋ 零写入**：新增单 owner 只读观察门 `SweetDispRscDoor.{h,cpp}`（接入 `files.arm64`，无任何写/触发/IRQ 接口）；`IOQcomRSCChannel` 保持全文件 `*(volatile uint32_t *)` 仅 2 处（display 模式永不走 `tcsWrite` 且显式拒绝 `sweet,rsc-executor`/`sweet,rsc-query`），`start()` 校验角色/compatible 交叉一致、`drv=0`、`intid=161`（`described-not-armed`）及 3 扇窗口后零读零写发布 `SweetDispRscDoor` 并输出独立前缀 `SWEET DISP RSC: phase=start ... reads=0 writes=0 irq=161 lease=required submit=not-ready executor=absent`；`observeDisplayWithLease(bindingID, leaseToken, out)` 在发出任何寄存器读前直接经 `sweet_clock_lease_door_validate()` 向 `IOQcomClockProvider` 核验真实租约（缺租约／本地伪造 token `<= 0x10000`／未绑定／已释放／门撤回均零 MMIO 拒绝，零反向回调 `SweetMDSS`），通过后仅经既有只读 `readRegister()` 读取 9 个已验证寄存器（DRV `id`/`config`/`seqBusy`/`errStatus`、wrapper `ctrl`/`override`/`power`、TCS `irqEnable`/`irqStatus`，按 `tcsCount = config & 63 ∈ [4,18]`、`ncpt ∈ [1,16]`、`major ∈ {1,2}`、`power bit12 == 0` 严审布局），保持 `writes=0`；`SweetMDSSNoC.inc::takeNoCRSC()` 在 `noCAdmission(true)` 通过后、任何 display RSC 写入前单次调用 `sweet_disp_rsc_door_observe(fRscClockBinding, fNoCClockToken, &obs)` 并输出 `SWEET MDSS RSC: channel-observe ...`，原 `SweetMDSS` 唯一写者与 `INTID 161` 所有权及 `initNoCRSC()`／TCS／`NOC ACK` 流程完全不变。
- **本机验证（已通过）**：
  - **端到端宿主测试（ASan/UBSan）**：`tools/tests/test-mh2lm-disp-rsc-channel.py`（真实 `IOQcomRSCChannel` apps+display 双实例＋`SweetDispRscDoor`＋`IOQcomClockProvider`＋`IOQcomDispCC`＋`SweetRPMh`＋`SweetMDSS`）＋`test-mh2lm-rsc-channel.py`（含 pristine 访问控制门）＋`test-mh2lm-rsc-database.py`＋17 套既有 display/DISPCC/clock 回归套件（20/20 全绿）。
  - **变异检验**：10/10 独立 C6-11 变异全杀（100%）。
  - **ARM64 交叉编译**：基于 `artifact-0191/buildtree` 真 XNU 环境编译 11 个显示/RSC/时钟/配置表目标文件（含 `IOQcomRSC.cpp`/`SweetDispRscDoor.cpp`/`SweetMDSS.cpp`/`KernelConfigTables.cpp`）全部 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-11` ＋ `make-c6-11-ring.py` ＋ `selftest-c6-11-auditor.py`（8/8 实编 C++ 产物行逐字节一致、17 合成环变体 1 正 16 负、与真 `0191` 环双向范围检查）及 `selftest-c6-10-auditor.py` 回归全绿。
- **0192 实机收口证据（2026-12-07）**：
  - 内核 `kernel.development.mh2lm`（`18,260,376 B`，SHA256 `4f27f308…`，`SHA256SUMS: OK`，构建树全部 92/92 份核心源码与 `f347d11` 逐字节一致）；打包脚本 `out-bs/mk16k-0192.sh`（新增 8 条 C6-11 符号门＋8 条字面量门及 `ADT_DISPCC` 中 `display-rsc-channel` 节点校验 `25,064 B` / `87329097…`，拿 `0191` 内核负向门禁报缺 `__ZN16IOQcomRSCChannel18publishDisplayDoorEv`，两趟 19 张镜像逐字节一致）；主图 `boot-16k-0192-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `60182173…`，内嵌 FAT ramdisk 抽回 `kernel.macho` 与 `kernel.macho.adt` 逐字节一致）；`fastboot boot` 一次亮屏进桌面，显示、触摸、亮度调节与完整息屏→亮屏恢复全部无异常。
  - 真环 `logs/sweetlog-0192-0.bin`（SHA256 `7dc652b6…`，`4,198,400 B`，`total=711672` / `flush_sequence=11` / 未回卷，7,769 行）经 `--c6-11` 全链审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0192-c6-11.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=268`、`console_rows.longest=251/254`。
  - **关键实机行序与真机硬件实测**：第 162 行 apps 实例独立启动（`SWEET RSC: phase=start ... id=0x10700 tcs=8 ncpt=16 irq=37 executor=channel`），第 167～176 行 display 实例独立零读零写启动（`SWEET DISP RSC: phase=irq drv=0 intid=161 described-not-armed` → 3 扇窗口 `0x1c00`/`0x3000`/`0x3fd4` → `phase=start reads=0 writes=0 irq=161 lease=required executor=absent`）；第 2441 行 `SWEET MDSS CLOCK: token=65538 state=2 mask=0x381`（`rsc-access` 租约达到 `Held`）后，第 2442～2444 行在首次写入前完成 9 读零写硬件观察（实测 SM8150 display DRV0：`id=0x10700 major=1 config=0x80000004 tcs=4 ncpt=16 ctrl=0 override=0x120 power=0 busy=0 err=0 irq-en=0 irq-st=0 reads=9 writes=0`）；随后第 2445 行 `SweetMDSS` 正常 `enter CLK` → 第 2577 行 `TCS_USE_OK returned` → 第 2578 行 `SWEET MDSS NOC: token=1 state=2 ACK mask=0x3e` 直至第 4860 行息屏 `operation=2` 与第 5639 行亮屏恢复 `operation=3`（全卡 `evidence=proven`/`card_evidence=true`/`unexpected=false`）。
  - **双向不兜底实测成立**：真 `0192` 交 `--c6-10` 拒（报含 C6-11 行），真 `0191` 交 `--c6-11` 报 `predates C6-11`，`--c6-10` 仍收真 `0191`。
  - **进度更新**：**C6-11 正式实机收口，C6 主进度推进至 11/14**；剩余 3 张卡为 **`C6-12 → C6-13 → C6-14`**。

### C6-12 原样提取 display ACTIVE 执行器

- **目标**：把 MDSS 的 display TCS 执行机制变为内部公共模块调用。
- **前置**：C6-11、C3-03 的公共模块可承载该实例差异。
- **需求与边界**：保持 MDSS 为 owner，保持 display 现有 IRQ／顺序／期限／VCD 边界；不移动 BCM 聚合，不与 apps 合并队列／缓存。
- **本地检验**：提取前后 display MMIO／结果轨迹一致；租约、晚 IRQ 和故障保留回归。
- **实机检验**：一个原 display 请求经模块完成本通道 IRQ 和原后置条件；apps 票据继续独立。
- **预期结果**：执行代码可复用，所有权未变。
- **失败归属**：C6-12 extraction／display-sequence／completion。

#### C6-12 实机收口（0193，C6 实机进度推进至 12/14，2026-12-07）

- **无状态公共模块提取（零所有权变更）**：
  - 新增纯无状态内部公共模块 `SweetDispRscExecutor.{h,cpp}`（接入 `files.arm64`，直接复用 `SweetRPMhExecutor.h` 公共类型，`SweetRPMhExecutor.cpp` 零改动，目标文件仅 4 个 `.text` 符号、零全局数据符号、零 `IOService`/`IOLock`/`mapDeviceMemory`/`IOTimerEventSource` 依赖）：
    - `arm()`：保持 display 原读序（先 `NIRQStatus` 后 `NIRQEnable`），拒绝 `~0u`（`ArmInvalid`）或未屏蔽挂起位（`irq & enabled`，`ArmStale`）。
    - `step()`：保持 Lineage display 写回读语义（仅 3 笔 pre-trigger `CONTROL` 写 `requireSync=true` 阻塞/超时，其余 payload/`WAIT`/`ENABLE`/`IRQEnable`/cleanup 均采集回读证据并立即推进，`w1c` 清除读 `NIRQStatus`）。
    - `verify()`：保持 display 原读序（`NIRQStatus` → `slot+NStatus` → `cmd[0..N-1]`）及 display VCD 提交掩码（非末条命令核验 `NIssued`，末条命令核验 `NIssued|NComplete`），原样填充 `SweetDispRscSample` 与 `unacknowledged`。
    - `stageCleanup()`：原样编排 3 笔 display ACTIVE 收尾写（`ENABLE=0`、`WAIT=0`、`IRQClear=bit` w1c），保留 `CONTROL`（`AMC+Trigger`）供下次复用。
  - `SweetMDSS.{cpp,NoC.inc}` 保持唯一硬件与 `INTID 161` 所有者，通过 `noCPortRead`/`noCPortWrite` 端口委托 `SweetDispRscExecutor`，不移动 BCM 聚合、不与 apps 合并队列或缓存；在首次自然 display ACTIVE 完成行（`SWEET MDSS NOC IRQ: fresh ACTIVE completion`）正上方单次打印归属行 `SWEET MDSS NOC: active-exec=module tcs=%u commands=%u open=%u owner=SweetMDSS irq=161`。
- **本机验证（已通过）**：
  - **提取前后 MMIO 轨迹逐位一致**：`tools/tests/test-mh2lm-disp-rsc-executor.py`（ASan/UBSan）含独立单元套件、4 符号零数据段检查、真实全栈提取前后 **673/673 笔 display RSC/TCS/wrapper/GIC MMIO 逐位一致**（SHA256 `23233696…`）、归属行紧邻首次完成、`write-readback` 超时、`stale-before-trigger`、`incomplete-irq`、晚/伪 `INTID 161` 忽略、在途租约丢失零回退与 apps 通道独立验证。
  - **全量回归（22/22 全绿）**：`test-mh2lm-disp-rsc-executor.py`＋`test-mh2lm-rpmh-executor.py`（apps 839/839 记录）＋`test-mh2lm-disp-rsc-channel.py`＋`test-mh2lm-rsc-channel.py`＋`test-mh2lm-rsc-database.py`＋全部 17 套 display/DISPCC/clock 回归套件全绿。
  - **变异检验**：10/10 独立 C6-12 变异全杀（100%）。
  - **ARM64 交叉编译**：基于 `artifact-0192/buildtree` 真 XNU 环境编译 12 个内核目标文件（含 `SweetDispRscExecutor.cpp`/`SweetRPMhExecutor.cpp`/`SweetMDSS.cpp`）全部 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-12` ＋ `make-c6-12-ring.py` ＋ `selftest-c6-12-auditor.py`（2/2 实编 C++ 产物行零归一化逐字节一致、13 合成环变体 1 正 12 负、与真 `0192` 环双向范围检查）及 `selftest-c6-11-auditor.py` 回归全绿。
- **0193 实机收口证据（2026-12-07）**：
  - 内核 `kernel.development.mh2lm`（`18,260,952 B`，SHA256 `759213f5…`，`SHA256SUMS: OK`，构建树全部 94/94 份核心源码与 `fcdbfe7` 逐字节一致）；打包脚本 `out-bs/mk16k-0193.sh`（新增 6 条 C6-12 符号门＋1 条归属字面量门，沿用 `0192` `ADT_DISPCC` `25,064 B` / `87329097…`，拿 `0192` 内核负向门禁报缺 `__ZN9SweetMDSS11noCPortReadEPvj`，两趟 19 张镜像逐字节一致）；主图 `boot-16k-0193-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `dfc8c5b1…`，内嵌 FAT ramdisk 抽回 `kernel.macho` 与 `kernel.macho.adt` 逐字节一致）；`fastboot boot` 一次亮屏进桌面，显示、触摸、亮度调节与完整息屏→亮屏恢复全部无异常。
  - 真环 `logs/sweetlog-0193-0.bin`（SHA256 `21479ae8…`，`4,198,400 B`，`total=1121960` / `flush_sequence=10` / 未回卷，11,940 行）经 `--c6-12` 全链审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0193-c6-12.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=268`、`console_rows.longest=251/254`。
  - **关键实机行序**：第 397 行 apps 独立执行器归属行（`SWEET RPMH: executor=delegated tcs=0 commands=1 open=0 hardware-owner=IOQcomRSCChannel`）不受干扰；第 2515 行 display 执行器归属行 `SWEET MDSS NOC: active-exec=module tcs=2 commands=1 open=0 owner=SweetMDSS irq=161` 紧邻第 2516 行首次自然 display ACTIVE 完成（`tcs=2 commands=1 entries=1`），全程完成全部 12 笔自然 display ACTIVE 完成（启动 `entries=1..4` → `token=1 state=2 ACK mask=0x3e`，息屏 `entries=5..8` → `token=1 state=4 ACK` → `operation=2`，亮屏恢复 `entries=9..12` → `token=3 state=2 ACK mask=0x3e` → `operation=3 data-restored=1 link-rebuilt=1 own-rails=0xf`），全卡 `evidence=proven`/`card_evidence=true`/`unexpected=false`。
  - **双向不兜底实测成立**：真 `0193` 交 `--c6-11` 拒（报含 C6-12 行），真 `0192` 交 `--c6-12` 报 `predates C6-12`，`--c6-11` 仍收真 `0192`。
  - **进度更新**：**C6-12 正式实机收口，C6 主进度推进至 12/14**；剩余最后 2 张卡：**`C6-13 → C6-14`**。

### C6-13 将 display 执行器所有权转交 channel

- **目标**：display DRV 的 TCS／IRQ／在途状态由公共 channel 唯一持有。
- **前置**：C6-12、C6-06；转交期间 clock/domain 依赖不会反向等待 MDSS gate。
- **需求与边界**：只迁 owner，通过已建立的资源租约访问 RSC；MDSS 暂保留 BCM 语义兼容层。旧方写入被冻结，新 channel 不调用等待中的 MDSS 取资源。
- **本地检验**：转交失败、在途排空、IRQ 生命周期及访问租约丢失；旧写入口不可达。
- **实机检验**：本通道 ownership epoch、旧写冻结、新请求 trigger／INTID／cleanup 全链；同时验证 apps 通道仍能完成原请求。
- **预期结果**：两个 RSC 分实例，物理 writer 及依赖方向清楚。
- **失败归属**：C6-13 handoff／resource-hold／IRQ-owner／completion。

#### C6-13 实机收口（0194，C6 实机进度推进至 13/14，2026-12-07）

- **设备树选主与单写者交接架构（仿 C3-04，全程单向 clock 租约门控）**：
  - **ADT 开关（`tools/mk-mh2lm-mdss-adt.py --display-rsc-executor`）**：要求同时开启 `--display-rsc-channel` 与 `--display-noc`；为 `arm-io/display-rsc-channel` 追加第 4 扇 GIC 窗口（`0x17a00000 / 0x10000`）与 `sweet,rsc-executor=1`，并同步为 `arm-io/mdss` 写入 `sweet,display-noc-delegated=1`（27 B，严守 Apple Device Tree 32 B 属性名上限），确保同一棵树严格单 owner。
  - **独立 INTID 161 线控与单 owner 门**：新增 `SweetDispLine.{h,cpp}`（接入 `files.arm64`，承接 INTID 161 GICD 几何校验／认领检查／编程／RWP 退休／掩码／触发准入）；扩展 `SweetDispRscDoor.{h,cpp}` 分配单调递增所有权 `epoch`（`dispRscEpochCounter`），统一接管平台 `extern "C" bool sweet_mdss_noc_irq(unsigned int intid)` 派发锁与单槽路由（同时为非委派兼容树提供 `sweet_disp_rsc_irq_claim_legacy()`，保证 channel 与 `SweetMDSS` 物理上不可能同时认领 INTID 161），发布 `SWEET DISP DOOR: phase=publish ... mode=executor epoch=%u stores=0 irqs=0`。
  - **`IOQcomRSCChannel` display 执行器模式**：`IOQcomRSC.{h,cpp}` 保持全文件仅 2 处 `*(volatile uint32_t *)`（唯一写入口 `windowWrite()` 位于 `tcsWrite()` 之后）；display 执行器模式映射第 4 扇 `display-gic`、创建独立 `IOWorkLoop` 与 `IOInterruptEventSource`、零写发布 `SweetDispRscDoor` 并输出 `phase=executor ... epoch=%u windows=4 ranges=4 stores=0 writes-at-start=0 workloop=own`；全部 `dispReadReg`/`dispWriteReg`/`dispPrepareLine`/`dispAdmitTrigger`/`dispArmTrigger` 均在触碰任何寄存器前直接经 `sweet_clock_lease_door_validate()` 向 `IOQcomClockProvider` 核验真实 `rsc-access` 租约（零反向等待 `SweetMDSS` gate）；顶半部 `handleIRQ()` 掩码 INTID 161 并投递到 channel 独立 workloop，`irqAction()` 调用 `SweetMDSS::noCCompletionThunk` 仅做无锁软件唤醒 `SweetMDSS::fNoCIRQEvent`。
  - **`SweetMDSS` 旧写与旧 IRQ 冻结**：当 `sweet,display-noc-delegated=1` 时，`SweetMDSSNoC.inc` 物理不映射 `fMaps[13..15]`（`fNoCRSC=fNoCTCSBase=fNoCWrapper=0`）、不映射 `fMaps[11]`、不认领 INTID 161（`fNoCIRQClaimed=false`, `fNoCIRQEntries` 恒为 `0`），启动打印 `disp-exec=delegated maps=none`；首次取 RSC 时绑定完成回调并登记 `fNoCDelegatedEpoch`，输出 `phase=delegate result=0 owner=IOQcomRSCChannel epoch=%u stores-here=0 irq-handlers-here=0`，全量 DRV/TCS/wrapper/line 操作经门转发（零直写回退），每次 `noCAdmission()` 校对 live `epoch == fNoCDelegatedEpoch`，首次 ACTIVE 完成正上方输出 `active-exec=delegated ... owner=IOQcomRSCChannel irq=161 epoch=%u channel-irqs=%u channel-stores=%u`（紧邻 `entries=0` 完成行）；暂保留 BCM 聚合语义层（留待 `C6-14`）。
- **本机验证（已通过）**：
  - **端到端宿主测试（ASan/UBSan）**：`tools/tests/test-mh2lm-disp-rsc-handoff.py`（独立 `SweetDispLine` 单元套件 ＋ 启动/重复/已占线拒绝与重启 `epoch` `1→2→3` 递增 ＋ apps 执行器 `INTID 37` 与 display 执行器 `INTID 161` 双实例同机全栈 `SweetScanoutActive` ＋ 只读/缺席 channel 零回退失败 ＋ 租约撤销零 MMIO ＋ 在途撤门与晚 IRQ 安全排空 ＋ 在途重启 `epoch` 漂移拦截）＋ 全部 27 套既有 RSC/display/DISPCC/clock 套件（**28/28 全绿**，含 `test-mh2lm-rsc-channel.py` pristine 访问控制门与 `test-mh2lm-disp-rsc-executor.py` 673/673 轨迹 parity）。
  - **变异检验**：**10/10** 独立 C6-13 变异全杀（100%）。
  - **ARM64 交叉编译**：基于 `artifact-0193/buildtree` 真 XNU 环境编译 13 个内核目标文件（含 `SweetDispLine.cpp`/`SweetDispRscDoor.cpp`/`IOQcomRSC.cpp`/`SweetMDSS.cpp`/`SweetDispRscExecutor.cpp`）全部 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-13` ＋ `make-c6-13-ring.py` ＋ `selftest-c6-13-auditor.py`（17/17 实编 C++ 产物行零归一化逐字节一致、16 个合成环变体 1 正 15 负、与真 `0193` 环双向范围检查）及 `selftest-c6-12-auditor.py`、`selftest-c6-11-auditor.py` 回归全绿。
- **0194 实机收口证据（2026-12-07）**：
  - 内核 `kernel.development.mh2lm`（`18,279,912 B`，SHA256 `f8da85ed…`，`SHA256SUMS: OK`，构建树全部 96/96 份核心源码与 `605a66f` 逐字节一致）；打包脚本 `out-bs/mk16k-0194.sh`（新增 29 条 C6-13 符号门＋11 条字面量门，`ADT_DISPCC` 启用 `--display-rsc-executor` `25,160 B` / `25601842…`，拿 `0193` 内核负向门禁精确拒收，两趟 19 张镜像逐字节一致）；主图 `boot-16k-0194-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `ce6c377f…`，内嵌 FAT ramdisk 抽回 `kernel.macho` 与 `kernel.macho.adt` 逐字节一致）；`fastboot boot` 一次亮屏进桌面，显示、触摸、亮度调节与连续两轮完整息屏→亮屏恢复全部无异常。
  - 真环 `logs/sweetlog-0194-0.bin`（SHA256 `6fdebdc6…`，`4,198,400 B`，`total=1897843` / `flush_sequence=14` / 未回卷，19,802 行）经 `--c6-13` 全链审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0194-c6-13.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=284`、`console_rows.longest=251/254`。
  - **关键实机行序**：第 120 行 `SweetMDSS` 声明 `disp-exec=delegated maps=none`（不映射 display RSC/TCS/wrapper/GIC、不认领 INTID 161）；第 134～154 行 display `IOQcomRSCChannel` 映射 4 扇窗口（含 `display-gic 0x10000`），第 151 行发布 `SWEET DISP DOOR: phase=publish ... mode=executor epoch=1 stores=0 irqs=0`，第 153～154 行零读零写启动 `executor=channel epoch=1 workloop=own`；apps 实例第 238～239／400～404 行完全独立（`INTID 37`）；第 2472 行 `rsc-access` 租约 `token=65538` 达到 `Held` → 第 2473～2474 行 `phase=install epoch=1` / `phase=delegate owner=IOQcomRSCChannel epoch=1 stores-here=0 irq-handlers-here=0` → 第 2475～2477 行 9 读 0 写观察（`owner=IOQcomRSCChannel`）→ 第 2478 行 `enter CLK` → 第 2554 行 channel 独立编程并启用 INTID 161（`phase=line epoch=1 owner=channel`）→ 第 2562 行 `active-exec=delegated tcs=2 commands=1 open=0 owner=IOQcomRSCChannel irq=161 epoch=1 channel-irqs=1 channel-stores=78` 紧邻第 2563 行首次完成（`entries=0`）；全环 **20/20 笔**自然 display ACTIVE 完成（含启动 `token=1 ACK mask=0x3e` 及两轮完整息屏 `operation=2` → 亮屏 `operation=3` `token=2..5`）全部由 `IOQcomRSCChannel` 完成，`SweetMDSS` 本地 IRQ 入口计数全程为 `entries=0`（全卡 `evidence=proven`/`card_evidence=true`/`unexpected=false`）。
  - **双向不兜底实测成立**：真 `0194` 交 `--c6-12` 与 `--c6-11` 均拒，真 `0193` 交 `--c6-13` 拒，`--c6-12` 仍收真 `0193`。
  - **进度更新**：**C6-13 正式实机收口，C6 主进度推进至 13/14**；仅剩最后 1 张 C6 卡：**`C6-14`（迁移一个不可拆分的 display BCM 投票组）**。

### C6-14 迁移一个不可拆分的 display BCM 投票组

- **目标**：一个现有有序 BCM／VCD 投票组的语义归属专用 voter 客户端。
- **前置**：C6-13、C3-08、C4-09；组成员与 commit／wait 边界已核实。
- **需求与边界**：一次只迁一个有原子／提交关系的组，不把 commit 依赖项拆开；其余组继续原兼容层，且每组只有一个聚合账本。后续组另建实例卡，不改算法。
- **本地检验**：原组成员、缩放、顺序、commit 和 ACK 轨迹一致；不同通道或 control 命令不被缓存吞掉。
- **实机检验**：该组自然请求记录全部成员及真实完成；数据票仍走 display RSC。其他组保持原状态。
- **预期结果**：一组数据带宽语义迁移通过，剩余组按实例继续。
- **失败归属**：C6-14/<group-ID> aggregation／encode／commit／completion。

#### C6-14 实机收口（0195，C6 全部 14/14 主卡实机完结，2026-12-07）

- **迁移对象与不可拆分 VCD 组边界（基于 0194 真机 SM8150 Command DB 实况）**：
  - **唯一不可拆分多成员组 `[MM1, MM0]`（共享 `vcd=4`）**：0194 真环实证 SM8150 显示侧 5 项 BCM 中仅 `MM1`（`0x50088`, `unit=1670000`, `width=32`, `vcd=4`）与 `MM0`（`0x50084`, `unit=1670000`, `width=64`, `vcd=4`）共享同一 VCD 并存在硬原子提交依赖（`cmd[0]=MM1` 无 `WAIT`/无 `COMMIT` `msg=0x10008`，`cmd[1]=MM0` 末条带 `WAIT+COMMIT` `msg=0x10108`、`data |= 1<<30`、`wait=0x2`、`enable=0x3`）；其余单成员组 `MC0`（`vcd=0`）、`SH0`（`vcd=1`）、`ACV`（`vcd=11`）保留在 `SweetMDSS` 兼容层，apps `CN0`（`vcd=5`）保持在 C4-09 `IOQcomRPMhBCM`（`IOQcomRPMhBCM.{h,cpp}` 零改动），display RSC 执行器保持在 C6-13 `IOQcomRSCChannel`（复用 `0194` ADT，无需新增 ADT 属性）。
  - **纯语义 voter 客户端 `IOQcomDispBCM.{h,cpp}`（接入 `files.arm64`，`SweetRPMh.h` 仅对 `SweetBCMInfo` 开放友元）**：零 MMIO、零堆分配、零锁、零 `IOService`/`IOTimerEventSource`；独揽 4 槽双端口 `[port[0], port[1]]` 聚合（`MM1` 逐端口最大 avg/peak 32B×1 缩放；`MM0` 端口 avg 之和与最大 peak 32B×2 编码）、VCD 独占性与元数据校验、脏状态短路（未变发 `count=0` `no-write`，任意一成员变动均原子发 2 条不拆分）、单账本（`commitGroup()` 仅在 display RSC ACK 清理后推进 `fApplied`/`fOwned`，`retireSlot()` 仅在 `result==kIOReturnSuccess` 推进槽位）。
  - **`SweetMDSS` 单账本与零回退边界**：`SweetMDSSNoC.inc` 校验 `MM1.vcd == MM0.vcd` 且不与 `SH0`/`MC0`/`ACV` 冲突（`mmVcdExclusive`）；委派树下若 VCD 非独占直接报错 `detail=vcd-not-exclusive` 返回 `kIOReturnUnsupported`（零回退写）；启用 `fDispBCMActive` 后，`SweetMDSS` 对 `MM1`/`MM0` 永不更新旧 `fNoCApplied`/`fNoCOwned`，仅由 `IOQcomDispBCM` 维护唯一聚合账本，同时兼容层继续独立提交 `MC0`/`SH0`/`ACV`。
- **本机验证（已通过）**：
  - **端到端宿主测试（ASan/UBSan）**：`tools/tests/test-mh2lm-disp-bcm-group.py`（独立 `IOQcomDispBCM` 单元与边界拒绝套件 ＋ 不对称单端口变化原子 2 条不拆组 ＋ 真实 SM8150 Command DB 全栈委派启动 / config-only `token=2` `no-write` 零 TCS 飞行 / 息屏释放 `[MM1=0, MM0=0x40000000]` / 唤醒重取 `token=3` ＋ 精确 TCS MMIO 写序 `MM1(0x10008/0x50088/no-commit) → MM0(0x10108/0x50084/commit) → wait=0x2 → enable=0x3` ＋ 单账本验证 `fNoCApplied[MM1/MM0]==0` & `fNoCOwned&(MM1|MM0)==0` ＋ Command DB VCD 冲突零回退拒绝 ＋ 在途撤门未 ACK 不推进账本 ＋ apps `CN0` 独立）＋ 17 套既有时钟/DISPCC/RSC/display/RPMh 回归套件（**18/18 全绿**，含 `test-mh2lm-rpmh-bcm-cn0.py` 与 `test-mh2lm-display-noc.py`）。
  - **变异检验**：**10/10** 独立 C6-14 变异全杀（100%）。
  - **ARM64 交叉编译**：基于 `artifact-0194/buildtree` 真 XNU 环境编译全部 **14** 个内核目标文件（含新增 `IOQcomDispBCM.cpp` 5,512 B 与 `SweetMDSS.cpp` 344,936 B）全部 `rc=0`。
  - **审计器自检**：`audit-clock-log.py --c6-14` ＋ `make-c6-14-ring.py` ＋ `selftest-c6-14-auditor.py`（8/8 实编 C++ 产物行零归一化逐字节一致、17 个合成环变体 2 正 15 负、与真 `0194` 环双向范围检查）及 `selftest-c6-13-auditor.py`、`selftest-c6-12-auditor.py` 回归全绿。
- **0195 实机收口证据（2026-12-07）**：
  - 内核 `kernel.development.mh2lm`（`18,280,400 B`，SHA256 `125c24fd…`，`SHA256SUMS: OK`，构建树全部 96/96 份核心源码与 `acfa33d` 逐字节一致）；打包脚本 `out-bs/mk16k-0195.sh`（新增 8 条 C6-14 符号门＋6 条字面量门，沿用 `0194` `ADT_DISPCC` `25,160 B` / `25601842…`，拿 `0194` 内核负向门禁精确报缺 `__ZN13IOQcomDispBCM10retireSlotEjPK14SweetBandwidthbi`，两趟 19 张镜像逐字节一致）；主图 `boot-16k-0195-gpioirq-panel-pipeline.img`（`35,545,088 B`，SHA256 `d4c80aba…`，内嵌 FAT ramdisk 抽回 `kernel.macho` 与 `kernel.macho.adt` 逐字节一致）；`fastboot boot` 一次亮屏进桌面，显示、触控、调亮度与完整息屏→亮屏唤醒全部无异常。
  - 真环 `logs/sweetlog-0195-0.bin`（SHA256 `fcb325db…`，`4,198,400 B`，`total=512231` / `flush_sequence=10` / 未回卷，5,737 行）经 `--c6-14` 全链审计一次 `rc=0`（报告 `scratch/artifact-0128/device-log-review-0195-c6-14.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（零新增）、`clock_lines_total=268`、`console_rows.longest=251/254`。
  - **关键实机行序（覆盖启动抬票 ＋ config-only `no-write` ＋ 息屏归零 ＋ 亮屏重取全四态，`encodes=3` / `commits=3` / `nowrites=1`）**：
    - **Apps `CN0` 独立**：第 2435 行 `SWEET RPMH BCM: name=CN0 owner=bcm-cn0` 照常独立运行；
    - **首次绑定与启动抬票（`token=1`）**：第 2472 行绑定 `group=mm-vcd owner=disp-bcm-mm vcd=4 members=2 mm1=0x50088/u=1670000 mm0=0x50084/u=1670000` → 第 2473 行编码 `encode count=2 mm1=0x50088:0x20000ef9 mm0=0x50084:0x60001df1 wait=0x2 enable=0x3` → 第 2605 行 display `IOQcomRSCChannel`（`epoch=1`, `entries=0`）完成 `commands=2` ACTIVE 事务 → 第 2609 行 ACK 后提交 `commit count=2 mm1=0x20000ef9 mm0=0x20001df1 owned=1` → `SWEET MDSS NOC: token=1 state=2 ACK mask=0x3e` → `operation=1`；
    - **Config-only 未变短路（`token=2`）**：`no-write mm1=0x20000ef9 mm0=0x20001df1 owned=1 count=0` → `SWEET MDSS NOC: token=2 state=2 ACK mask=0`（零 TCS 飞行）；
    - **息屏归零（`token=1 state=4`）**：`encode count=2 mm1=0x50088:0 mm0=0x50084:0x40000000 wait=0x2 enable=0x3` → `commands=2 entries=0` 完成 → `commit count=2 mm1=0 mm0=0 owned=1` → `ACK mask=0x3e` → `operation=2 parked=1 data-parked=1`；
    - **亮屏重取（`token=3 state=2`）**：`encode count=2 mm1=0x50088:0x20000ef9 mm0=0x50084:0x60001df1 wait=0x2 enable=0x3` → `commands=2 entries=0` 完成 → `commit count=2 mm1=0x20000ef9 mm0=0x20001df1 owned=1` → `ACK mask=0x3e` → `operation=3 data-restored=1 link-rebuilt=1 own-rails=0xf`；全卡 `evidence=proven`/`card_evidence=true`/`unexpected=false`。
  - **双向不兜底实测成立**：真 `0195` 交 `--c6-13` 与 `--c6-12` 均拒，真 `0194` 交 `--c6-14` 拒，`--c6-13` 仍收真 `0194`。
  - **里程碑**：**C6-14 正式实机收口，C6 全部 14/14 主卡（C6-01～C6-14，含子卡 C6-03b/C6-03c/C6-09b）实机全数完结。**
