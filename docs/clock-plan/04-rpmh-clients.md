# C4：RPMhCC 与其他资源客户端

[返回总计划](../CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md)。各卡默认遵守[总计划 3.5 共享约束](../CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md#35-所有卡共享的默认约束)，卡内只写特有边界。状态：C4-01 已实机收口（0158 默认档四行全中，见下）；C4-02 起未开始。

## 阶段目标与退出条件

RPMhCC 从只读注册到一个时钟票逐步实现；缓存与各资源客户端分别落地。首版只声明 ACTIVE 支持，未实现 SLEEP／WAKE 的请求明确拒绝。共享通道不等于共享聚合算法。

### C4-01 初始化 RPMhCC 并注册一个只读资源

- **目标**：使 IOQcomRPMhCC 可匹配并解析一个真实 clock 类型资源。
- **前置**：C1-02／03、C3-02；channel 可发现但不要求此卡写入。
- **需求与边界**：取得通道句柄、DB 元数据及该 clock 的类型／偏移／频率语义；先只发布身份、rate／capability。缺资源或错类型拒绝，不创建另一个 TCS／IRQ owner。
- **本地检验**：资源缺失、类型不匹配、通道晚出现／撤回；普通外设不能提交裸命令地址。
- **实机检验**：clock ID、资源身份、通道和只读查询命中；submit 能力关闭，写计数零。
- **预期结果**：一个 RPMh clock 已登记，但未声称可以开启。
- **失败归属**：C4-01 discovery／metadata／registration。

#### 样本选择：`xo.lvl`（ARC，slave 3）

C0-04 清单里**没有任何消费者点名 RPMh clock**，所以本卡的样本不为满足某条需求，而是让"发现／元数据／注册"三段各自可判。理由按证据强度排序：

1. **同命名空间已被本机每 boot 验证。** `cx.lvl`／`mx.lvl`／`mmcx.lvl` 是 C3-02／C3-05 每 boot 实际解码的 ARC 资源：`*.lvl` 命名空间、slave 3、`levels[0]==0` 且严格递增这三条在本机是既成事实，不是推断。
2. **固件自己点名 `xo.lvl`。** `scratch/charge-history-0119/firmware-decompressed.bin` 的 PDC set-point 表自 0x15a344 起连续给出 `cx.lvl`、`mx.lvl`、`xo.lvl`、`vrm.soc`、`display`，与 vendor 表里的资源名逐字相同。
3. **rate 可在同一 boot 内互证。** cc1 的 XO 解码给出 19200000（C2-03／0157），C2-08 的计数器测到 19199963 Hz（−1 ppm）。本卡发布的 `rate=19200000` 因此标 `declared`，旁边就有同 boot 的独立见证；`rfclka1`（38.4 MHz）与 `lnbclka2/3` 在本机没有独立见证，选它们会让"rate 已发布"变成不可审计的自证。
4. **一个资源同时证两条通路。** ARC 的 aux 阶梯走 C3-02 的解析路径，地址走 command DB 的 slave／对齐规则；VRM 样本只证地址，BCM 样本要走 C3-04 的 TCS，都不属本卡。

排除：`lnbclka2/3`（VRM，无需求、无见证）、`rfclka1/2/3`（同上，且本机未用 38.4 MHz）、任何 BCM 资源（需要提交通路，属 C4-02 之后）。

唯一没被既有 ring 证过的环节是"DB 里确有 `xo.lvl` 条目"。若实机显示没有，本卡按 `resource-absent` 明确拒绝并转 C4-01b 换样本；不接受退化成默认值。

#### 三方一致（本卡唯一的新不变式）

一个 clock 资源要三处同时承认才成立：

| 来源 | 提供 | 不一致时 |
|---|---|---|
| ADT 节点 `sweet,rpmhcc` | `sweet,rpmh-clock-name`、`-class`、abi、variant | `name-mismatch`／`class-mismatch`／`variant-mismatch`，拒绝启动 |
| vendor 表（本 backend 内） | name、class、offset、on／off 编码、fixed rate | 表里无该名字 → `unknown-resource` |
| command DB（SweetRPMh 的页） | address、ARC 阶梯 | 缺条目／阶梯非法／同名多条都汇成一条 `resource-absent`，`result=` 是 DB 自己的判定；DB 侧另有 `SWEET RPMH CLOCK: ... gate=header\|class\|aux\|matches` 一行说明是哪一类 |

DB 页仍只有一个主人：`SweetRPMh::describeClock(name,class,desc)` 按名字回答，描述体字段只对本 backend 开放（friend）。因此**不产生第二个 mapper，也不给普通消费者裸地址接口**。本卡不取通道、不碰 `fTCS`、没有 store：`registerWrites()` 必须为 0。

#### 只读语义（rate 从哪来，state 为什么是 none）

- `clk_rpmh` 没有 halt 位，也没有可回读的寄存器：AP 只写 command array。故 `kind=3 (vote)`、`halt=0 (none)`，`copyClockState` 打印 `readback=none`，**不伪造 enable 位**。
- rate 不是测量值，是 vendor 表的静态 `.rate`（`clk_rpmh_recalc_rate` 直接返回它，没有寄存器能与之矛盾）。故 `configuredHz=19200000`、`rateKnown=1`，行内必须同时出现 `rate-source=declared`；本卡不声称"测得 19.2 MHz"。
- `caps=QueryRate` 一项（`0x2`），不含 `Enable`：句柄 enable 因此在任何写入之前以 `capability-absent` 被拒。
- `pinned=1`：vendor 表把 XO 在 SLEEP 状态也投票（`BIT(WAKE)|BIT(ACTIVE)|BIT(SLEEP)`），即结构上不是可关对象；这是声明，不是观测。
- `accessDeps=0`、`domain=0`：一次投票不碰任何控制器寄存器，故不声明 CX 依赖；通道要求是**结构性**的——拿不到描述体就不注册，资源根本不出现。

#### 验收（实机）

一次启动的 ring 里应同时出现下面这些行。**下面按 0158 实际打印形式逐字抄**，不是按设计意图改写——两处最容易写错的地方是：注册行打的是 `controller=cc3:0x0`（单数，`controllers` 只在收尾行出现），而 `enable=-536870201` 只出现在 opt-in 列表的 enable／diag 两行上，注册行没有任何 enable 字段。

- 新控制器：`planID=C1 resource=cc3:0x0 consumer=provider phase=register result=0 generation=3`（既有的 `cc7` 顺延成 `generation=4`）；
- `planID=C4 resource=rpmh phase=register result=0 controller=cc3:0x0 clocks=1 writes=0`；
- `planID=C4 resource=cc3:0x1 clock=xo.lvl phase=access result=0 slave=3 address=0x30090 levels=4 offset=0 on=0x3 off=0 declared-hz=19200000 rate-source=declared readback=none`；
- `planID=C4 resource=rpmh phase=access result=0 channel=sweet-rpmh tcs=0 map=0 writes=0`；
- `planID=C4 resource=cc3:0x1 consumer=rpmh phase=clock kind=3 halt=0 caps=0x2 parents=0 domain=0 access=0 pinned=1`；
- `planID=C4 resource=cc3:0x1 phase=decode result=0 detail=vote-declared clock=xo.lvl slave=3 address=0x30090 levels=4 offset=0 on=0x3 off=0 hz=19200000 rate-source=declared readback=none`；
- 第 14 个探测。**这三行打的是 `planID=C1` 而不是 `C4`**——它们属于 provider 的 opt-in 列表，provider 不认识卡号，只认识资源名与 generation；把 `planID=C4` 钉进判据就会永远匹配不上真机。token 数会随既有卡增长，所以钉"指向 `cc3:0x1` 且是最后一个"，不钉数字本身：`planID=C1 resource=cc3:0x1 consumer=sweetclock-diag token=N generation=3 phase=bind result=0 bindings=14` → `… phase=enable result=-536870201 detail=capability-absent` → `planID=C1 resource=cc3:0x1 consumer=xo.lvl token=N generation=3 phase=diag result=0 info=0 state=0 deps=0 depReason=ready enable=-536870201 caps=0x2 parents=0 domain=0`；
- 收尾：`planID=C1 consumer=sweetclock-diag phase=diag-done result=0 detail=zero-writes writes=0 controllers=4 probes=14`；
- DB 页自己那一行：`SWEET RPMH CLOCK: name=xo.lvl metadata ready slave=3 address=0x30090 levels=4 low=0 high=128`。

判据：`controllers` 3→4、`probes` 13→14、`writes=0` 不动、`enable` 为 `capability-absent`（`0xe00002c7`）。任一不符即本卡未过。

**0158 结果：四行全中（2026-12-03）。** `logs/sweetlog-0158-0.bin`（`8bd6ee0f…`，头 `total=334991`／`seq=13`，环未回卷，开机最早的时钟行还在）跑 `scratch/artifact-0128/audit-clock-log.py --c2-03 --c4-01 --allow-baseline-drift` rc=0，`rpmh` 判决体给 `registration{controller=cc3:0x0, clocks=1, generation=3, writes=0}`、`listing{token=14, bindings=14, enable=-536870201, decode_rows=1, depReason=ready}`、`channel{tcs=0, map=0, writes=0}`，`agrees_with_owner=true`——判的是 DB 页那行给出的 `address`／`levels` 与后端 access、decode 两行里的 `address`／`levels` 逐值相同，加上地址对齐 class 3（`>>16==3`、`&3==0`）、`low==0`、`0<high<=0xffff`；它不判硬件，也不判读回。与 0157 的同位置对照：`diag-done` 从 `controllers=3 probes=13` 变成 `controllers=4 probes=14`，`cc7` 的 `generation` 从 3 变 4，第 13 个探测仍是 `cc2:0x2`，第 14 个是新出现的 `cc3:0x1`。全环 `writes=` 共六处、值全是 `0`。**WARN／ERROR 不漂移**：clock WARN 四条与 0157 逐条同形（只有 `generation=3→4` 这两个字不同，仍是 `parent-clock-absent` 一条、`domain-absent` 三条）；全环唯一 ERROR 是 C3-08 自测故意超限那条 `phase=refuse token=0 kind=selftest-over count=5 limit=4 ncpt=16 ledger=20`，0157 的环里逐字节同一条，与本卡无关。这条 ERROR 决定了真环只能走 `--allow-baseline-drift`：严档的 `check_baseline()` 要求全环零 ERROR，而这条自测行自 0153 起就每 boot 都在；漂移档不是放宽判定，它把这条行**点名**（断言出现且只出现一次、b32 参照里没有），再按 WARN 种类做等值比较。

#### 本地检验

refusal 矩阵逐条：缺 abi／variant 不符／节点 name 不在表内／class 与表不符／DB 缺条目／DB 阶梯非法——每一条都要求"未注册、无 decode 行、writes 保持 0"。

- **后端 fixture**（`tools/tests/test-mh2lm-rpmhcc-backend.py`，530 行／82 条断言）：编译仓库里的 `IOQcomRPMhCC.cpp` 与真实 `SweetRPMh.cpp`，不改类关键字、不改访问段（否则内核才执行的 private／protected 规则在主机上永远不触发），ASan／UBSan 全绿。三条身份拒绝（缺 abi、variant 不符、表内无该名）发生在任何查表与通道接触之前；DB 的三类不一致（缺条目、阶梯非法、同名多条）都汇成一条 `resource-absent`，`result=` 保留 DB 自己的判定码，DB 侧那一行再点明是 `gate=aux` 还是 `gate=matches`。重入被拒为 `already-started`，stop 行把页面、provider 节点和那一个 owner 引用逐项还清（`released=1 withdrawn=1`），之后 `registeredWrites()` 仍为 0。
- **增量而不是复制**：opt-in 列表落在 `controllers=2 probes=5`，比同一夹具不注册本后端时各多一条；新那一条的 enable 列就是本后端的 `capability-absent` 拒绝，所以"多一个 controller"同时证明登记与拒绝。
- **source 断言**：本 backend 的翻译单元内没有对窗口的 store（不覆写 `writeRegister`／`registerWrites`），`registerWrites()` 只有基类的结构性零。
- **审计自检**（`scratch/artifact-0128/selftest-rpmhcc-auditor.py`）：131 例（5 正／126 负）0 误判，另 4 条人设边界检查——无 C4 行的 ring 用 `--c4-01` 必须拒（`c4-flag-without-rows`），C6-02／C6-01／C3-08 的 ring 被 `--c4-01` 判读必须拒。
- **负对照**：0157 原始 ring 直接交 `--c2-03 --c4-01`，审计器拒绝（`controllers=3`、无 C4 行）。"4／14 与 `writes=0`"不是盖章就能过的。

以上是本地地面真值；实机那一半已由 0158 补齐（见上"0158 结果"），本卡不再有待验项。下一张是 C4-02：把同一资源的 ACTIVE 开启票真正提交通道，届时 `writes` 才允许离开 0。

### C4-02 提交一个 RPMh clock 的 ACTIVE 开启票

- **目标**：通过统一时钟句柄完成一个资源的开启请求。
- **前置**：C4-01、C3-04／07 的通用事务完成及故障状态合同；补齐 RPMh clock 样本卡及允许的持票／撤回条件。
- **需求与边界**：仅一个资源／一种编码，使用既有 channel 接口；所需 ACK 完成后更新本方 applied。保持原有供电保护，不顺带请求 sleep／wake。
- **本地检验**：编码独立比对，未接受／未 ACK／超时不变成完成，错误通道拒绝。
- **实机检验**：`clock request→resource command→TCS trigger→fresh IRQ→complete` 全链命中；能观测时钟运行时另记运行证据，ACK 本身只证明本方命令完成。
- **预期结果**：一个 clock 的 ACTIVE 开启票可用；不宣称远端物理频率已测量。
- **失败归属**：C4-02 encode／submit／ACK；底层不可用记 blockedBy=C3-04。

### C4-03 撤回一个 RPMh clock 的本方票

- **目标**：只撤回本消费者取得的 ACTIVE 票。
- **前置**：C4-02；消费者已停止使用且样本允许撤回。
- **需求与边界**：按资源规定的完成要求提交 disable，不强制远端 aggregate OFF；不实现其他状态集。
- **本地检验**：继承票／无权撤票拒绝；其他消费者仍持票时本方撤回不覆盖其需求；失败保留已知账本。
- **实机检验**：新 token 命中实际撤票命令及规定完成；若其他 master 状态不可观测，明确只验本方票，随后用已验开启恢复。
- **预期结果**：本方票生命周期闭合，不推导物理 clock-off。
- **失败归属**：C4-03 ownership／withdraw／completion。

### C4-04 聚合两个指向同一资源的 clock 别名

- **目标**：两个时钟句柄共享一个底层 RPMh 资源账本而不互相覆盖。
- **前置**：C4-03、C1-05 的公共账本合同本地通过；不依赖 C2-05 的 GCC 实机样本。
- **需求与边界**：仅选择一个真实别名对；按已核实资源语义聚合 ACTIVE。AO／普通别名的 sleep 差异先保存在描述中，不伪实现低功耗票。
- **本地检验**：A/B 开启、分别撤回、重复操作；ACTIVE 物理转换数量符合聚合；不支持的 context 明确拒绝。
- **实机检验**：两个诊断消费者使用真实别名，A 撤回后 B 仍有需求且无错误 disable，B 撤回才提交聚合变化。
- **预期结果**：别名共享可证；不能建立两个独立 last-write-wins 账本。
- **失败归属**：C4-04 alias-map／aggregate／context-admission。

### C4-05 为幂等 ACTIVE 状态增加 confirmed 去重

- **目标**：已确认且语义相同的状态请求无需重复发送。
- **前置**：C4-04、C3-07。
- **需求与边界**：仅对白名单幂等资源启用；key 含 channel／DRV、资源及 context，并保持完成要求。requested／pending／confirmed 分离；有序批次、控制位及 BCM commit 默认不参与此去重。
- **本地检验**：重复 confirmed 状态无新发送；重复 pending 不伪 ACK；超时后同值不命中 confirmed；不同状态集／通道不得串缓存。
- **实机检验**：合法同值请求两次，第二次记录 cache-hit 且 trigger 计数不增；改变值仍产生真实事务。
- **预期结果**：省略冗余状态写入，调用者仍取得确定完成来源。
- **失败归属**：C4-05 key／eligibility／confirmed-hit。

### C4-06 增加单通道缓存失效操作

- **目标**：channel epoch 失效后，旧 confirmed 状态不再被用于省略请求。
- **前置**：C4-05。
- **需求与边界**：先提供受控失效入口，仅使对应通道的传输确认缓存变 unknown；保留消费者需求，不自动重投或撤票。真实掉电恢复另在 C8 实现。
- **本地检验**：失效前后同值请求、另一通道隔离、在途 generation 不能被新 epoch 误完成。
- **实机检验**：无硬件掉电的显式诊断失效后，同值合法请求重新产生 trigger／ACK，另一通道缓存不变。
- **预期结果**：失效语义可验；不把软件失效测试当成硬件掉电恢复。
- **失败归属**：C4-06 invalidate／epoch／resubmit。

### C4-07 迁移一个现有 VRM rail 的资源语义

- **目标**：让一个已用 rail 的聚合／编码归属 VRM 客户端，继续使用公共 channel。
- **前置**：C3-02／04／08；原 rail 的合法票与保护规则可复查。
- **需求与边界**：只迁移一个 rail，保留原 typed 接口、限制、供电 fence、共享用户保护及命令顺序；其余 rail 仍走兼容语义层。换第二种 VRM 类型需另卡。
- **本地检验**：新旧聚合值和命令轨迹一致；非法电压／最后撤票／部分失败规则不弱化。
- **实机检验**：该 rail 一次现有自然合法请求走新客户端并 ACK，其他 rail 仍由原语义层处理；不靠实际关掉共享 rail 证明迁移。
- **预期结果**：一条供电资源可迁移；没有新增电压策略。
- **失败归属**：C4-07 aggregation／encoding／fence；TCS 错误保留底层 phase。

### C4-08 迁移现有显示 corner 请求到 ARC 客户端

- **目标**：把现有显示 corner 的资源语义从混合服务分离，保持既有依赖链。
- **前置**：C3-02／04，原 ARC 接口及依赖链可复查；不要求先迁移无关的 VRM rail。
- **需求与边界**：原样保留 CX／MX／MMCX 依赖及未知继承父级 guard；一个显示 corner 请求是本卡唯一接口目标，不增加新 corner、自动 DVFS 或冷上电。
- **本地检验**：原有升降链、受保护父级、部分 ACK／失败账本与旧实现一致；不将 corner 数值当毫伏。
- **实机检验**：一个原有显示 corner 获取／撤回场景命中新客户端，逐级票值和 ACK 次序符合原合同；普通显示路径保持。
- **预期结果**：ARC 语义独立，原有能力与未证边界不变。
- **失败归属**：C4-08 level-map／dependency-order／partial-state；需要新算法则从本卡拆出。

### C4-09 迁移 apps CN0 到配置带宽客户端

- **目标**：把现有 CN0 配置通路票归属 BCM voter 客户端。
- **前置**：C3-02／04／08；原 CN0 样本和应用通道明确。
- **需求与边界**：只迁移 CN0，保留编码、聚合、顺序及 commit／完成语义；数据带宽仍在 display RSC。不将任意 BCM 统一按最大值或任意同值去重。
- **本地检验**：新旧 CN0 命令／聚合轨迹一致，bytes/s 单位及边界、commit 不丢失，发错通道拒绝。
- **实机检验**：原有 CN0 自然请求命中新客户端和 apps IRQ；没有新增 display 数据票。
- **预期结果**：配置带宽客户端独立，但未声称整个 interconnect 框架完成。
- **失败归属**：C4-09 scale／encode／commit／channel-route。
