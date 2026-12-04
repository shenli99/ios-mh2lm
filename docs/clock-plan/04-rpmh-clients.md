# C4：RPMhCC 与其他资源客户端

[返回总计划](../CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md)。各卡默认遵守[总计划 3.5 共享约束](../CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md#35-所有卡共享的默认约束)，卡内只写特有边界。状态：C4-01 已实机收口（0158 默认档四行全中，见下）；C4-02 已实机收口（0159 九段全链同一条 token，见下）；C4-03 已实机收口（0161 环 rc=0：三飞全链，登记/句柄/diag 三处 `caps=0x302` 一致；0160 那一处登记行自漂已并成同一个常量，见下）；C4-04 已实机收口（0162 六条聚合行、三条飞行）；C4-05 已实机收口（0163 命中一条／miss 两条，`submit` 仍 3）；C4-06 已实机收口（0164 失效一次、同值重问成为真命令）；C4-07 已实机收口（0165 环 rc=0：一条 rail 的聚合与编码归 VRM 客户端，另三条仍走兼容层）；**C4-08 已实机收口**（0166 环 rc=0：corner 三段链的映射／折叠／guard／顺序／账本归 ARC 客户端，五段 `cx7→mx7→mmcx6→mx6→cx2`、ACK 与 0165-1 逐字节相同；通道保留 TCS、一段一条命令、100 ms 期限与那条逐字不变的 ACK 行）。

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

以上是本地地面真值；实机那一半已由 0158 补齐（见上"0158 结果"），C4-01 不再有待验项。C4-02 已在同一张 ring 的同一批行上把边界挪开一段：`caps` 从 `0x2` 变成 `0x102`，句柄 enable 不再被 `capability-absent` 拦在门外，而是真的提交一条命令——所以 0159 起要看的不再是"有没有被挡"，而是"挡开之后那条命令到底走完了没有"。`writes=0` 仍然成立，理由变了：从"本卡不写"变成"写的是通道，不是这个后端"。

### C4-02 提交一个 RPMh clock 的 ACTIVE 开启票

- **目标**：通过统一时钟句柄完成一个资源的开启请求。
- **前置**：C4-01、C3-04／07 的通用事务完成及故障状态合同；补齐 RPMh clock 样本卡及允许的持票／撤回条件。
- **需求与边界**：仅一个资源／一种编码，使用既有 channel 接口；所需 ACK 完成后更新本方 applied。保持原有供电保护，不顺带请求 sleep／wake。
- **本地检验**：编码独立比对，未接受／未 ACK／超时不变成完成，错误通道拒绝。
- **实机检验**：`clock request→resource command→TCS trigger→fresh IRQ→complete` 全链命中；能观测时钟运行时另记运行证据，ACK 本身只证明本方命令完成。
- **预期结果**：一个 clock 的 ACTIVE 开启票可用；不宣称远端物理频率已测量。
- **失败归属**：C4-02 encode／submit／ACK；底层不可用记 blockedBy=C3-04。

#### 编码与持票（本卡唯一的新不变式）

开启不是"写一个使能位"，是"提交一条命令并等它自己的回答"；本卡要钉的是这对 `address`／`level` 从后端嘴里说出来之后，**没有在任何一站被重新解释**。

- **编码只有一句话的出处**：`address`／`slave` 取三方一致之后那个描述体，`level` 取 vendor 表的 `onValue`（`xo.lvl` 是 `3`，`levels=4`）。`encode`／`submit`／`ack` 三行把同一对值各打一遍，判据是**三处逐值相同**，加上与 DB 页 `SWEET RPMH CLOCK:` 那行的 `address`／`levels` 相同；不是"看起来像"。
- **0 不是开启**：通道侧在受理前就拒 `level==0`（撤票编码，属 C4-03）、拒 `address==0`、拒 `address>>16==0`、拒 `level>=16`，全部 `kIOReturnBadArgument` 且不写一个字。后端侧另拒 `onValue==0` 或 `onValue>=levels`（`encoding-absent`）。两处都拒，是因为"名字叫开启、编码是撤回"这种行比崩溃更难查。
- **一个后端一个消费者**：`fVoteClient` 在第一次 enable 时才 `attachConsumer`，一直用到 stop；第二次开启不是第二个消费者，也不会长成第二个账本槽。`attach` 行的 `client=` 是这个 id。
- **同一地址不排队**：`selectClockTCS` 在任何写入之前扫两个 TCS 的已启用槽，发现同一 `address&~15` 直接 `Busy`——第二次同一个地址的命令要是排进队，就等于替调用方发明了一个顺序和一个聚合；`admit` 另外拒同一 `(kind, client, rail)` 尚未完成的请求。槽位只从 `emptyTCS` 里挑，且第一次写入前用同一个函数把槽再问一遍（这一问覆盖"挑槽之后、落第一个字之前被别人抢走"的窗口），不一致就整笔作废。
- **不设"已 applied 就直接返回"的快路径**：重复开启是一次新的命令，账本只记最后一笔 token／generation。要不要"因为已经开着所以什么都不做"，是调用方的语义，不是后端的（C1 层已有自己的需求账本）。

#### 完成语义（applied 是什么，不是什么）

- **只有成功分支才置 applied**：命令已触发、本槽完成位与 fresh IRQ 都读到、且通道回显的 `address`／`level` 与提交的一致。`verdict=complete` 说的是"我这条命令完成了"，行尾自己把话说完：`own command complete, remote aggregate and physical rate unverified`。
- **三种"没完成"都不变成完成**：`Pending` 等 `200×3 ms` 仍是 `Pending` → `ack-timeout`（`Timeout`）且不记 applied；有答案但 `state!=Complete` 或 `applied==0` → `ack-failed`，`result=` 用通道自己的码、`uncertain` 一并打出；连状态都读不到 → `status-absent`。三条路径都不碰 `fApplied`，旧账本原样留着，下一次 submit 从头问。
- **受理与完成分开写**：`submit` 行打的是"已受理、尚未触发"，`ack` 行打的是结果；中间那段是 `SWEET APPS QUEUE` 的 dispatch、`SWEET RPMH IRQ` 的 completion 和通道自己的 `clock ACTIVE ACK`。四行缺一行，本卡就只有"提交过"而没有"完成过"。
- **失败会隔离**：一次 uncertain 失败置 `fPoisoned`，同一 boot 之后所有提交一律 `not-accepted`，不重试、不复位——把可能半写的槽留在原处，等下一次启动重建，比在原地猜更安全。
- **撤销不在这里**：`Disable`／`SetRate`／`Reset` 依旧不声明，句柄侧仍以 `capability-absent` 拒绝；provider 的准入允许投票型资源声明 `QueryRate|Enable`，但 `QueryConfig|Disable|SetRate|Reset` 仍一律拒——`Enable` 放开的是"一条命令"，不是"一类写入"。

#### 被拒的形状（拒绝词表）

| 场景 | 行（`planID=C4 resource=cc3:0x1 clock=xo.lvl` 之后） | 返回 |
|---|---|---|
| 不是本卡的样本 | 无行（`localID!=1` 或未解析） | `kIOReturnNotFound` |
| 通道／描述体不在（防御） | `phase=encode result=-536870184 detail=channel-absent` | `NotReady` |
| `onValue` 不是声明过的 on 状态（防御） | `phase=encode result=-536870201 detail=encoding-absent level=%u levels=%u` | `Unsupported` |
| `attachConsumer` 被拒 | `phase=attach result=%d detail=client-refused` | 通道的码 |
| 未受理（mode≠2／已隔离／重复／槽忙） | `phase=submit result=%d detail=not-accepted token=%llu` | 通道的码 |
| 读不到投票状态 | `phase=ack result=%d detail=status-absent token=%llu` | 通道的码 |
| 等满仍 Pending | `phase=ack result=-536870186 detail=ack-timeout state=%u token=%llu; no local applied` | `Timeout` |
| 有答案但不是完成 | `phase=ack result=%d detail=ack-failed state=%u rc=%#x uncertain=%u token=%llu` | 通道的码，没有则 `IOError` |
| 完成但编码不符 | `phase=ack result=-536870198 detail=encoding-mismatch asked=%#x/%u wrote=%#x/%u` | `IOError` |

`channel-absent` 与 `encoding-absent` 在实机上不可达，理由是结构性的：注册本来就不接受"没有通道／没有 DB 回答"的树（那是 C4-01 的 `channel-absent`／`resource-absent`，在注册前就退出），而 ADT／DB 门禁只放行 `onValue` 落在声明阶梯内的样本（`on=0x3`、`levels=4`）。它们留在 encode 里，是为了让"level 是声明过的 on 状态"成为本后端自己的判断而不是假设：将来换表若出现 `onValue=0` 或 `onValue>=levels`，拒绝发生在碰通道之前，而不是发一条含义相反的票出去。

#### 与 C3-04／07 的关系（本卡依赖什么，不重复验什么）

- **模式前置**：通道要 `sweetdisplayresources=2`（mode 2）才拥有 trigger 与完成 IRQ；mode 不是 2 时提交在 `launchClockVote` 里以 `NotPermitted` 拒，后端如实转成 `not-accepted`。这是 C3-04 的地基，本卡不重验它。
- **一条命令的最小形状**：mask 本槽 IRQ 线 → 清 latched 位 → `Message=WriteACK` → `Address` → `Data=level` → `Wait=1` → `Enable=1` → `Control=0` → `Control=AMC` → 放开 IRQ 线；`fCommandCount=1`、`fCommandMask=1`、事务期限 100 ms。字序是 C3-07 已经在这只 boot 上跑过的轨道组那一套，本卡只换了载荷。
- **底层不可用不是本卡的失败**：完成路径若判 `invalid-completion`／`incomplete-irq`，过错记在 C3-04 的事务合同上（`blockedBy=C3-04`）；本卡自己的失败只算 encode／submit／ACK 三段。

#### 验收（实机）

一次启动的 ring 里，下面这些行必须**同一条 boot、同一次 enable、同一个 token** 连起来。`T` 是本次投票的 token，`G` 是本次飞行的 generation，`S` 是 `fClients` 槽位，`N` 是消费者 id——**这四个数字不互相推**：`T` 才是真正的连接键，`S` 与 `N` 只各自在队列行和 attach 行上出现。

- `planID=C4 resource=cc3:0x1 clock=xo.lvl phase=encode result=0 kind=vote halt=0 slave=3 address=0x30090 offset=0 level=3 levels=4 hz=19200000 rate-source=declared readback=none handle=N`；
- `planID=C4 resource=cc3:0x1 clock=xo.lvl phase=attach result=0 client=N; one channel consumer for this backend's votes`；
- `SWEET APPS QUEUE: phase=dispatch kind=clock-vote client=S resource=1 token=T seq=0 depth=0 wait=direct`；
- `planID=C4 resource=cc3:0x1 clock=xo.lvl phase=submit result=0 token=T kind=clock-vote address=0x30090 level=3; admitted, not yet triggered`；
- `SWEET RPMH IRQ: fresh ACTIVE completion tcs=0 commands=1 entries=E; cleanup pending`，且它是本 boot 的**第一条**完成（`admit` 先备执行器，所以 `SWEET RPMH: executor=delegated tcs=0 commands=1 open=0 hardware-owner=IOQcomRSCChannel` 这一行紧贴在它上面）；
- `SWEET RPMH: token=T clock ACTIVE ACK address=0x30090 level=3 generation=G; vote held, physical rate unverified`；
- `planID=C4 resource=cc3:0x1 clock=xo.lvl phase=ack result=0 token=T generation=G applied=1 address=0x30090 level=3 verdict=complete; own command complete, remote aggregate and physical rate unverified`；
- 列表侧：`planID=C1 resource=cc3:0x1 consumer=sweetclock-diag token=N generation=3 phase=enable result=0`（**没有 detail 字段**，成功行不带原因）、`… consumer=xo.lvl … phase=diag result=0 info=0 state=0 deps=0 depReason=ready enable=0 caps=0x102 parents=0 domain=0`（`enable=0` 而不是 `-536870201`）；
- 收尾行换形：`planID=C1 consumer=sweetclock-diag phase=diag-done result=0 detail=votes-applied votes=1 writes=0 controllers=4 probes=14`；
- 停止：`planID=C4 resource=rpmh phase=stop result=0 released=1 withdrawn=1 detached=1 applied=1`。

判据（0159 实机已判中，九段全中，见下）：上面九段（`encode`→`attach`→`dispatch`→`submit`→`IRQ`→`ACK`→`ack`→列表两行→收尾）全链命中；`enable=0`、`votes=1`、`writes=0`、`controllers=4`、`probes=14` 不动。**`writes=0` 的含义从"不写"变成"写的不是这个翻译单元"**：命令数组仍在通道手里，本后端的 `registerWrites()` 依旧是基类的结构性零。ACK 本身只证明本方命令完成——物理频率、远端聚合、别的 master 一概不宣称；要观测运行速率得另有证据（C2-08 的计数器或后续卡）。

`dispatch` 行的 `client=` 打的是 `fClients` **槽位**，`attach` 行的 `client=` 打的是消费者**id**（`++fNextClient`）：0153 起两者不再差 1，所以审计器只钉 `slot < id`（两条关于同一消费者的行都得指得通），绝不钉 `id==slot+1` 这种启动相关的算术。

#### 实机结果（0159）

`logs/sweetlog-0159-0.bin`（`118f3430…`，头 `total=337757`／`seq=8`／环 4 MiB 未回卷，4137 行）跑 `scratch/artifact-0128/audit-clock-log.py --c2-03 --c4-02 --allow-baseline-drift` rc=0，九段全链同一条 token：

| 行 | 内容（节选） |
| --- | --- |
| 370 | `phase=decode result=0 detail=vote-declared clock=xo.lvl slave=3 address=0x30090 levels=4 … hz=19200000` |
| 371 | `phase=encode result=0 kind=vote halt=0 slave=3 address=0x30090 offset=0 level=3 levels=4 … handle=14` |
| 372 | `phase=attach result=0 client=2; one channel consumer for this backend's votes` |
| 376 | `SWEET APPS QUEUE: phase=dispatch kind=clock-vote client=1 resource=1 token=1 seq=0 depth=0 wait=direct` |
| 377 | `phase=submit result=0 token=1 kind=clock-vote address=0x30090 level=3; admitted, not yet triggered` |
| 379 | `SWEET RPMH: executor=delegated tcs=0 commands=1 open=0 hardware-owner=IOQcomRSCChannel` |
| 380 | `SWEET RPMH IRQ: fresh ACTIVE completion tcs=0 commands=1 entries=0; cleanup pending` |
| 381 | `SWEET RPMH: token=1 clock ACTIVE ACK address=0x30090 level=3 generation=1; vote held, physical rate unverified` |
| 385 | `phase=ack result=0 token=1 generation=1 applied=1 address=0x30090 level=3 verdict=complete; own command complete, remote aggregate and physical rate unverified` |
| 386 | `planID=C1 resource=cc3:0x1 consumer=sweetclock-diag token=14 generation=3 phase=enable result=0`（无 detail） |
| 387 | `… consumer=xo.lvl token=14 generation=3 phase=diag result=0 info=0 state=0 deps=0 depReason=ready enable=0 caps=0x102 parents=0 domain=0` |
| 收尾 | `planID=C1 consumer=sweetclock-diag phase=diag-done result=0 detail=votes-applied votes=1 writes=0 controllers=4 probes=14` |

审计器落成的对象：`vote={token:1, client:2, level:3, address:"0x30090", flight_generation:1, dispatch:{resource:1,seq:0,depth:0,wait:"direct"}, irq:{tcs:0,commands:1}, applied:1, verdict:"complete"}`；`channel={tcs:0,map:0,writes:0}`；`listing={token:14,generation:3,bindings:14,info:0,state:0,deps:0,depReason:"ready",enable:0,decode_rows:1}`；`clock_phase_counts_c4={access:2,clock:1,register:2,bind:1,decode:1,enable:1,diag:1,encode:1,attach:1,submit:1,ack:1}`。`dispatch.client=1 < attach.client=2` 正是只钉 `slot < id` 的那条：真正把九段串起来的是 `token=1`。

**与 0158 相比只变一处受控变化**：同一棵树（ADT `1211353f…`／24604 B 未动）、同一个 `xo.lvl`（`address`／`levels`／`hz`／`pinned` 一致）、同一个消费者 `token=14`；变的是 `enable` 从 `-536870201`（`capability-absent`）变成 `0`，并因此长出 `encode`／`attach`／`submit`／`ack` 四段与该 boot 的第 1 条 fresh 完成。`writes=0` 仍是结构性零（命令数组在通道手里）。`clock_warn=4`／`clock_error=0` 与 0158 逐条同形；严档仍只因 C3-08 自测行 `phase=refuse token=0 kind=selftest-over count=5 limit=4 ncpt=16 ledger=20`（第 383 行，每 boot 一条，自 0153 起）而需 `--allow-baseline-drift`，与 C4 无关。

**没有 `phase=stop` 行**：本 boot 没走到后端 stop（0158 同样没有），那一行仍由 fixture 判。**注意本轮的票是持着的**：`xo.lvl` 的 level 3 就是厂商表的 on 值，命令只是把 APPS 这一侧的 ACTIVE 请求重新声明成它本来就在的值；撤回要等 C4-03，届时这条持票才有配对的那一半。

**两条负对照在真环上成立**：0158 环交 `--c4-02` rc=1（`C4 clock: expected one exact row, got 0`，缺 encode／ack 四段），0159 环交 `--c4-01` 也 rc=1（`caps=0x102` 对不上旧人格的 `0x2`）。人格不互相兜底。

#### 本地检验

- **后端 fixture**（`tools/tests/test-mh2lm-rpmhcc-backend.py`，编译仓库原文 + 真实 `SweetRPMh` + 按设备页布局搭的 command DB，ASan／UBSan）：`resourceMode=2` 下成功例断言 `caps==0x102`、`disable()` 仍 `NotPermitted`、五条行文逐字命中、`addressWords(0x30008)==before+1`（**通道的**地址数组多了一笔，不是本文件的窗口）、`registerWrites()==0`；失败例覆盖第二个投票、回显地址不符（`sleepCorrupt`）、等满超时、坏 ACK（`sleepBadAck` 写回 `(1<<8)` 只有 issued 没有 complete → `ack-failed`／`uncertain=1`／之后 `not-accepted`）；列表例断言 `enable=0 caps=0x102` 与 `detail=votes-applied votes=1 writes=0 controllers=2 probes=5`。
- **投票引擎 fixture**（`tools/tests/test-mh2lm-rpmh-clock-vote.py`）：只驱动 `SweetRPMh` 这一层——一条 ACTIVE 票在轨道组的字序里落进 slot 0、`applied` 只在 fresh 完成后才为 1、`level=0` 在第一次 store 之前被拒（当作撤票）、同地址第二次命令被拒、无 ACK 则 `uncertain` 且没有 applied；轨道账本一分不动（`ACK` 行末尾 `vote held, physical rate unverified`）。
- **回归**：新的收尾行形（`detail=… votes=%u writes=%llu`）让三处既有断言失效，`test-mh2lm-gcc-backend.py`／`test-mh2lm-dispcc-backend.py` 的 `detail=zero-writes` 改钉 `detail=zero-writes votes=0`；`test-mh2lm-clock-provider.py` 与 `test-mh2lm-display-service.py` 只锚 `detail=zero-writes`，不需要改。五个 fixture 串行 rc=0。
- **审计人格 `--c4-02`**（叠在 `--c2-03` 上，隐含 `--c4-01`）：把 `clock`／`enable`／`handle` 三行改成 C4-02 的形状（`caps=0x102`、`enable` 成功行无 detail、`handle … enable=0`），并要求 `encode`／`attach`／`submit`／`ack` 各恰好一条、顺序 `owner,declared,provider,channel,clock,register,bind,decode,encode,attach,submit,ack,enable,handle`、`submit↔ack` 之间恰好一条 `fresh ACTIVE completion commands=1` 与恰好一条通道 ACK、`dispatch.client < attach.client`、`diag-done` 的 `votes=1`。收尾行也换形，所以 `--c4-02` 下 `votes=` 是必填字段。
- **审计自检**（`scratch/artifact-0128/make-rpmhccvote-ring.py`＋`selftest-rpmhccvote-auditor.py`）：生成器 15 行／2 正例（`ok`、`stale-tail`）／87 负例，自检 **89 例 0 误判**，另 5 条人设边界——无 C4 行的环用 `--c4-02` 拒、只给 `--c4-01` 时 enable 形描述体被拒、0158 那张只有 C4-01 四行的环用 `--c4-02` 必须以缺证据拒。负例覆盖编码（地址／等级／阶梯／handle／kind／halt／来源）、join（token／generation／地址／等级）、顺序、重复（ack／attach／IRQ／通道 ACK）、越权（多一条写／多一条陌生 C4 行）、以及"别的控制器复用同一个 token"。
- **两条负对照**：0158 的 C4-01 环交 `--c4-02` 必须拒；C4-02 的环交 `--c4-01` 也必须拒（`caps=0x102` 对不上旧人格的 `0x2`）。人格不互相兜底，这是两张卡各自独立判读的证据。

### C4-03 撤回一个 RPMh clock 的本方票

- **目标**：只撤回本消费者取得的 ACTIVE 票。
- **前置**：C4-02；消费者已停止使用且样本允许撤回。
- **需求与边界**：按资源规定的完成要求提交 disable，不强制远端 aggregate OFF；不实现其他状态集。
- **本地检验**：继承票／无权撤票拒绝；其他消费者仍持票时本方撤回不覆盖其需求；失败保留已知账本。
- **实机检验**：新 token 命中实际撤票命令及规定完成；若其他 master 状态不可观测，明确只验本方票，随后用已验开启恢复。
- **预期结果**：本方票生命周期闭合，不推导物理 clock-off。
- **失败归属**：C4-03 ownership／withdraw／completion。

#### 撤票在这棵树里是什么

ARC class 的命令只有一个数据字：这条资源在本 master 侧的等级声明。C4-02 写的是厂商表声明的 on 值（`xo.lvl` 的 level 3），**撤票写的是同一张表声明的 off 值**（level 0，也就是命令 DB 阶梯的第一级 `levels[0]`）。对 RPMh 的 clock 资源来说，0 不是"把这条资源关掉"，而是"本 master 不再对它提要求"：聚合是各 master 取大，我们的 0 不改变别的 master 的声明，也不改变这条 clock 在物理上继续跑的事实。所以本卡的撤票有三个要件：

- **是一条真命令**：与开启票同样的字序、同样 1 条命令、同样要本槽完成位与 fresh IRQ，不是本地把记录擦掉就算撤了。AC 行只证明本方这条 retire 命令完成，行尾照旧把话说完。
- **不强制 aggregate OFF**：我们只撤自己这一票。别的 master 若还举着这条资源，聚合值由它决定；本卡既不改写也不推导，`physical clock-off` 要等能观测其他 master 的卡。
- **不替调用方恢复**：撤票成功后本方不再持票，要不要重新开启是调用方的语义（本轮 diag 会再开一次，把这只 boot 末端的持票状态恢复成 0159 的样子）。

#### 持票账本（谁的票，凭什么能撤）

通道在 `finish()` 的投票成功分支里记下这条资源当前**由谁持票**：`fClockVoteClient`（消费者 id）、`fClockVoteAddress`／`fClockVoteLevel`（写进数组的那一对）、`fClockVoteToken`／`fClockVoteGeneration`（取票那条命令的身份）。**只有写这笔账的消费者能撤它**，而且只能撤一次：

- 没持票（从未取过票，或已经撤过）→ 拒，`no-held-vote`；
- 持票者是别人 → 拒（本卡里结构与 `selectClockTCS` 同源：一条资源同时只有一条命令在数组里，所以"别人的票"在本轮不可达，拒绝保留是为了让 C4-04 的别名复用接上它）；
- 描述体与持票不符（地址不同，或撤票等级不是该描述体的 `levels[0]`）→ 拒，`BadArgument`，行里写 `not-accepted`；
- 撤票本身失败 → **持票记录原样留着**，下一次撤票从头问，不重试、不复位；`uncertain` 失败照 C4-02 的合同置 `fPoisoned`。

账本只在撤票完成时清：`fClockVoteClient=0`，四个字段归零。撤票完成的判断和开启完全同形——`state==Complete` 且 `applied`，回显的 `address`／`level` 与提交的一致。

#### 被拒的形状（拒绝词表）

| 场景 | 行（`planID=C4 resource=cc3:0x1 clock=xo.lvl` 之后） | 返回 |
|---|---|---|
| 不是本卡的样本 | 无行（`localID!=1` 或未解析） | `kIOReturnNotFound` |
| 本方没有持票 | `phase=encode result=-536870174 detail=no-held-vote handle=%llu` | `NotPermitted` |
| 通道不在（防御） | `phase=encode result=-536870184 detail=channel-absent` | `NotReady` |
| off 值不是声明过的 off 状态（防御） | `phase=encode result=-536870201 detail=encoding-absent level=%u levels=%u` | `Unsupported` |
| 通道拒撤（没持票／不是持票者／描述体不符／重复／隔离） | `phase=submit result=%d detail=not-accepted token=%llu` | 通道的码 |
| 读不到撤票状态 | `phase=ack result=%d detail=status-absent token=%llu` | 通道的码 |
| 等满仍 Pending | `phase=ack result=-536870186 detail=ack-timeout state=%u token=%llu; no local withdrawal` | `Timeout` |
| 有答案但不是完成 | `phase=ack result=%d detail=ack-failed state=%u rc=%#x uncertain=%u token=%llu` | 通道的码，没有则 `IOError` |
| 完成但编码不符 | `phase=ack result=-536870198 detail=encoding-mismatch asked=%#x/%u wrote=%#x/%u token=%llu` | `IOError` |

`no-held-vote` 与 `encoding-absent` 在实机上不可达，理由是结构性的：句柄侧 `disable()` 之前一定先 `enable()` 成功过（本轮 diag 的次序就是它），而 ADT／DB 门禁只放行 `offValue==levels[0]==0` 的样本。它们留在 encode 里，是为了让"撤的是自己那条票、撤的是声明过的 off 值"成为本后端自己的判断，而不是默认前提。

#### 与 C3-04／07 的关系

- **模式前置**同 C4-02：通道要 `sweetdisplayresources=2` 才拥有 trigger 与完成 IRQ；不是 mode 2 时提交在 `launchClockWithdraw` 里以 `NotPermitted` 拒，后端转成 `not-accepted`。
- **一条命令的最小形状**与开启票逐字同形（mask → clear latched → `Message=WriteACK` → `Address` → `Data=off` → `Wait=1` → `Enable=1` → `Control=0` → `Control=AMC` → 放开 IRQ 线），`fCommandCount=1`、`fCommandMask=1`、100 ms 事务期限。本卡不新增任何字序，只换载荷与账本。
- **底层不可用仍记在 C3-04**：完成路径判 `invalid-completion`／`incomplete-irq` 时 `blockedBy=C3-04`；本卡自己的失败只算 ownership／withdraw／completion 三段。

#### 验收（实机）

一次启动的 ring 里，撤票要证明的是**一条票的完整生命周期**：取票 → 撤票 → 已验开启恢复。三段是三条命令、三个不同的 token（`T1<T2<T3`）与三个 generation（`G1<G2<G3`）；消费者 id（`N`）与槽位（`S`）只用来把队列行和列表行对到同一次启动，不参与连接。

- 取票段与 0159 逐字相同：`phase=encode … kind=vote … level=3 …`、`phase=attach result=0 client=N`、`dispatch kind=clock-vote … token=T1`、`submit … kind=clock-vote address=0x30090 level=3`、fresh 完成、`clock ACTIVE ACK address=0x30090 level=3 generation=G1; vote held, physical rate unverified`、`phase=ack … applied=1 … verdict=complete`、`phase=enable result=0`；
- 撤票段：`phase=encode result=0 kind=withdraw halt=0 slave=3 address=0x30090 offset=0 level=0 levels=4 hz=19200000 rate-source=declared readback=none handle=N`、`dispatch kind=clock-withdraw client=S resource=1 token=T2`、`submit … kind=clock-withdraw address=0x30090 level=0`、又一条 fresh 完成（本 boot 的第二条）、通道 `SWEET RPMH: token=T2 clock WITHDRAW ACK address=0x30090 level=0 generation=G2; own vote retired, remote aggregate and physical rate unverified`、后端 `phase=ack result=0 token=T2 generation=G2 withdrawn=1 address=0x30090 level=0 verdict=complete; own retire command complete, remote aggregate and physical rate unverified`、列表 `phase=disable result=0`（**无 detail**）；
- 恢复段：再一条 `phase=encode … kind=vote … level=3`、`dispatch`／`submit`／fresh 完成／`clock ACTIVE ACK … level=3`／`phase=ack … applied=1`、列表 `phase=enable result=0`；
- 列表侧：`… consumer=xo.lvl … phase=diag result=0 … enable=0 caps=0x302 parents=0 domain=0`；收尾 `planID=C1 consumer=sweetclock-diag phase=diag-done result=0 detail=votes-applied votes=1 writes=0 withdrawals=1 controllers=4 probes=14`；
- 停止：`planID=C4 resource=rpmh phase=stop result=0 released=1 withdrawn=1 detached=1 applied=1`（恢复过的票仍在手上）。

判据：`encode` 三条（`vote`／`withdraw`／`vote`）、`submit` 三条、`ack` 三条、`attach` 一条、`enable` 两条、`disable` 一条、`diag` 一条；三条命令的 token 互不相同且递增，`withdraw` 那条的 `level=0`、`address` 与开启票相同；两条 fresh 完成属于同一 boot 且命令数各为 1；`caps=0x302`（`QueryRate|Enable|Disable`），`writes=0` 仍是结构性零。**`withdrawn=1` 只说明本方 retire 命令完成**：远端聚合、别的 master、物理频率一概不宣称。

#### 本地检验

- **投票引擎 fixture**（`tools/tests/test-mh2lm-rpmh-clock-vote.py`，只驱动 `SweetRPMh` 这一层）：持票后撤票走的是同一条飞行、同一个字序，只有 `Data` 字是描述体的 off 梯级（`0`），地址与开启票逐字相同；**飞行中账本仍是开启票的**（`fClockHeldToken` 指着旧 token），清账只发生在 `WITHDRAW ACK` 那一个分支——成功退出后五个 `fClockHeld*` 字段与 `fClockWithdraw` 全归零，而旧 token 的查询已经变成 `NotFound`（一个消费者只留一个答案，撤票是它的新飞行）。拒法四种都不落字也不动账本：无票 `NotPermitted`、非持票人 `NotPermitted`、持票人报了别的地址 `BadArgument`、报的不是描述体第一级（含 `level=3`——那是开启值）`BadArgument`，外加 `count=0`／地址为空在入口就被挡。失败路径单独一段：撤票等满超时 → `Failed`／`uncertain`／没有 applied，`clock withdraw failed rc=…` 与 `vote still recorded as held, no retry/reset` 两行都在，账本原封不动，随后撤票与开启票一律 `NotReady`（`fPoisoned` 之后本 boot 什么都不起）。轨道账本一分不动。
- **后端 fixture**（`tools/tests/test-mh2lm-rpmhcc-backend.py`，编译仓库原文 + 真实 `SweetRPMh` + 按设备页布局搭的 command DB，ASan／UBSan）：成功例走 `enable → disable → enable`，断言 `caps==0x302`、`disable()` 返回 0、`kind=withdraw`／`clock-withdraw … level=0; admitted, not yet triggered`／`ack … withdrawn=1 … own retire command complete, remote aggregate and physical rate unverified` 三条行文逐字命中、列表 `phase=disable result=0`（无 detail）、收尾 `detail=votes-applied votes=1 writes=0 withdrawals=1 controllers=2 probes=5`、`stop … released=1 withdrawn=1`。失败例覆盖 `no-held-vote`（未开启直接 `disable()`，本文件自己的拒绝）、等满超时（`ack-timeout` 且**没有** `withdrawn=1`／`verdict=complete`）、坏 ACK → `ack-failed`／`uncertain` 之后提交一律 `not-accepted`、以及通道侧拒绝不冒充本文件词表（`phase=refuse kind=clock-withdraw`，不带 `no-held-vote`）。
- **列表 fixture**（`tools/tests/test-mh2lm-clock-provider.py`）：provider 层只钉它自己那一半——`pinned` 时钟的 `disable()` 是 `NotPermitted` 且后端 `disables==0`，非 pinned 的 `disable()` 成功并打印 `phase=disable result=0`；`caps=0x302` 与 `withdrawals=1` 属于后端 fixture（provider 的 TestController 自报 caps）。`detail=zero-writes` 的旧锚 `detail=zero-writes votes=0 writes=0 withdrawals=0` 在 gcc／dispcc 两条 fixture 里改钉。
- **审计人格 `--c4-03`**（叠在 `--c2-03` 上，隐含 `--c4-02`）：把时钟行改钉 `caps=0x302`，要求三条 `encode`（`vote`／`withdraw`／`vote`）、三条 `submit`、三条 `ack`、一条 `attach`、两条 `enable`、一条 `disable`，十条单行严格递增（`owner,declared,provider,channel,clock,register,bind,decode,attach,handle`），三次飞行按窗口 join 而不按「恰好一行」（窗内 `encode<dispatch<submit<fresh 完成<通道 ACK<ack`），`withdraw` 段 `level=0` 且地址与开启票相同，三个 token 严格递增、三个 generation 严格递增，每条 `submit↔ack` 之间恰好一条 fresh 完成与一条通道 ACK（撤票段必须是 `WITHDRAW ACK`），收尾 `withdrawals=1`；账本口径 `votes={cast:2,retired:1,held_at_end:1}`——第二次开启票是恢复，不是第三条新票。
- **审计自检**（`scratch/artifact-0128/make-rpmhccwithdraw-ring.py`＋`selftest-rpmhccwithdraw-auditor.py`）：生成器 14 行／2 正例（`ok`、`stale-tail`）／65 负例，自检 **67 例 0 误判**，另 6 条人设边界——无 C4 行／只给 `--c4-01`／只给 `--c4-02` 三种环用 `--c4-03` 必须以缺证据拒，0159 的环（只有开启段）交 `--c4-03` 也必须拒。负例覆盖缺撤票段、撤票等级不是 0、撤票地址漂移、三个 token 里复用同一个、`caps` 仍是 `0x102`、两条 ACK 串位、`withdrawals=0`、以及"把撤票那一行的 verdict 说成物理 clock-off"（`supply stopped` 之外的说法一概不认）。
- **两条负对照**：0159 环交 `--c4-03` 必须拒（在 `clock` 行就被拒：`caps=0x102` 对不上 `0x302`，还到不了撤票段；"有 caps、缺撤票行"那种半截环由自检里的负例单独覆盖）；本轮环交 `--c4-02` 必须拒（`caps=0x302` 与三条 encode 都对不上旧人格）。人格不互相兜底。
- **回归**：六个仓库 fixture 串行 rc=0（`rpmhcc-backend`／`gcc-backend`／`rpmh-executor`／`clock-provider`／`dispcc-backend`／`rsc-executor-door`）再加投票引擎 fixture；CI 的六条 C4-03 标记与既有 164 条一起校验，170 条全部在源码里命中。

#### 实机结果（0160）：三条飞行都在，登记行自漂一处

0159 之后的第一张环（`logs/sweetlog-0160-0.bin`，`total=324375 seq=8`）把撤票这一整段走完了，而且走得比本地预演更干净：

| 段 | 行号 | 内容 |
| --- | --- | --- |
| 开启票 | 371/376/377/380/381/385 | `encode … kind=vote … level=3 levels=4`、`dispatch kind=clock-vote`、`submit token=1 … level=3`、fresh `commands=1`、`token=1 clock ACTIVE ACK address=0x30090 level=3 generation=1`、`ack token=1 generation=1 applied=1 … verdict=complete` |
| 撤票 | 388/389/390/391/392/393 | `encode … kind=withdraw … level=0`、`dispatch kind=clock-withdraw`、`submit token=2 … level=0`、**第二条** fresh `commands=1`、`token=2 clock WITHDRAW ACK address=0x30090 level=0 generation=2; own vote retired …`、`ack token=2 generation=2 withdrawn=1 … own retire command complete …` |
| 恢复 | 395/396/397/398/399/400 | 再一条 `kind=vote … level=3`，`token=3 clock ACTIVE ACK … generation=3`、`ack … applied=1` |

列表侧 `phase=enable result=0`／`phase=disable result=0`／`phase=diag-done result=0 detail=votes-applied votes=1 writes=0 withdrawals=1 controllers=4 probes=14` 三行也都在，`writes=0` 结构性成立。

**但环在第一条单行上就被拒了**：`C4 clock: expected one exact row, got 0`
（`--c2-03 --c4-03 --allow-baseline-drift`）。第 221 行是

`planID=C4 resource=cc3:0x1 consumer=rpmh phase=clock kind=3 halt=0 caps=0x102 parents=0 domain=0 access=0 pinned=1`

而第 387 行的句柄回答是 `caps=0x302`。这不是审计器认窄了，是后端自己在同一份产物里说了两句不同的话：`publishClocks()` 印的是写死的 `QueryRate|Enable`，`copyClockInfo()` 印的是这一卡的三位。C4-02 那轮两处一起改过（`git show 0d2438e`：发布行与信息结构各改一行），C4-03 只改了 `copyClockInfo()`，于是登记行留在了上一卡。**这类自漂不应该靠人记得成对改**：现在两处都求值同一个 `static const uint32_t kIOQcomRPMhCapabilities`（`IOQcomRPMhCC.cpp`），fixture 也随之换了断言口径——三位在文件里各只出现一次、只在一个表达式里、`caps=%#x` 只有一行、`kIOQcomRPMhCapabilities` 恰好三次（定义＋两个读点），而不是原先的「每处各出现 N 次」。

**其余证据不必等 0161**：把这一处 `0x102` 换成 `0x302` 的副本环（长度不变，`/tmp/ring0160-capsfixed.bin`）交同一人格，整个 `--c4-03` 判词成立且 rc=0——三飞的行号、token 1/2/3、generation 1/2/3、`votes={cast:2,retired:1,held_at_end:1}`、`listing.withdrawals=1` 全部如实记下。也就是说 0161 只有这一行要重证，其余段落是同一份已实测的证据。

#### 实机结果（0161）：登记行改正，C4-03 实机收口

`logs/sweetlog-0161-0.bin`（`305f1f85…`，4,198,400 字节；头 `ring=4194304 total=386842 seq=37`）。取环偏晚，但环没回卷：`total` 只有环的 9%，解码后第 1 行就是 `Darwin Kernel Version …`，全环只有一处 banner，末行是 SpringBoard 之后的 AKS 行——一次启动的头尾都在，没有丢段。

**未改一个字节的环，第一次就 rc=0**（`--c2-03 --c4-03 --allow-baseline-drift`）：三飞的行号、token 1/2/3、generation 1/2/3、`level=3 → 0 → 3`、两条 fresh `commands=1`、`WITHDRAW ACK … own vote retired`、`ack … withdrawn=1`、`votes={cast:2,retired:1,held_at_end:1}`、`listing.withdrawals=1`、`diag-done … votes=1 writes=0 withdrawals=1 controllers=4 probes=14` 与 0160 逐段相同。唯一要重证的那个字也到位了：第 **205** 行

`planID=C4 resource=cc3:0x1 consumer=rpmh phase=clock kind=3 halt=0 caps=0x302 parents=0 domain=0 access=0 pinned=1`

——登记行现在和句柄、和 `diag` 行说同一句话。这不是靠字符串改对了：从产物链接档案里抽出 `IOQcomRPMhCC.cpo` 反汇编，`publishClocks`（`0x98c: mov w8,#0x302`）与 `copyClockInfo`（`0xd00: mov w8,#0x302; str w8,[x2,#0x10]`）各自生成同一个立即数，全文没有 `0x102` 残留。

**两环 C4 窗口的全部差异只有两处**：一个是上面那个 `caps`，另一个是 `diag` 行的 `generation` 从 3 变成 2。后者不是缺陷，是登记顺序：provider 的 slot generation 按 publish 顺序发号，0160 是 cc1→cc2→cc3→cc7（cc3=3），0161 是 cc1→cc3→cc2→cc7（cc3=2）。同一环内每个消费者的 `generation` 都跟着自己那一枚控制器走（token 12/13 绑 cc2 得 3，token 14 绑 cc3:0x1 得 2），审计的 join 用的正是这个值，所以它不可能是自由参数——两环各自自洽。

**人格互不兜底也在真环上验了双向**：0159 环交 `--c4-03` 在 `clock` 行就拒，0161 环交 `--c4-02` 同样在 `C4 clock: expected one exact row, got 0` 处拒——一卡的锚只有它自己那一轮能命中。

C4-03 到此在实机上收口：自己那条 ACTIVE 票走完整条命令的 `off` 梯级交回去，登记/句柄/diag 三处口径一致；结束时环上仍持着一票（demo 的恢复），判词照旧只说「own vote retired, remote aggregate and physical rate unverified」。

#### 失败归属

- **ownership**：撤的是不是自己那条票、持票账本有没有被别人覆盖——C4-03。
- **withdraw**：off 编码、命令字序、通道受理——C4-03。
- **completion**：本槽完成位与 fresh IRQ 的判读——C3-04 的事务合同（本卡只负责把结果如实记成 `ack-timeout`／`ack-failed`／`status-absent`，不改判据）。
### C4-04 聚合两个指向同一资源的 clock 别名

- **目标**：两个时钟句柄共享一个底层 RPMh 资源账本而不互相覆盖。
- **前置**：C4-03、C1-05 的公共账本合同本地通过；不依赖 C2-05 的 GCC 实机样本。
- **需求与边界**：仅选择一个真实别名对；按已核实资源语义聚合 ACTIVE。AO／普通别名的 sleep 差异先保存在描述中，不伪实现低功耗票。
- **本地检验**：A/B 开启、分别撤回、重复操作；ACTIVE 物理转换数量符合聚合；不支持的 context 明确拒绝。
- **实机检验**：两个诊断消费者使用真实别名，A 撤回后 B 仍有需求且无错误 disable，B 撤回才提交聚合变化。
- **预期结果**：别名共享可证；不能建立两个独立 last-write-wins 账本。
- **失败归属**：C4-04 alias-map／aggregate／context-admission。

#### 别名对为什么是这一对

`clk-rpmh.c:96-131` 的 `__DEFINE_CLK_RPMH` 一次定义**两个** `struct clk_rpmh`：两者的 `.res_name`、`.res_en_offset`、`.res_on_val`、`.res_off_val`、`.rsc`、`.rate` 逐字相同，只有 `.valid_state_mask` 与 `.hw.init.name` 不同，并且互为 `.peer`。SM8150 的这一对是 `clk-rpmh.c:411` 的

```c
DEFINE_CLK_RPMH_ARC(sm8150, bi_tcxo, bi_tcxo_ao, "xo.lvl", 0x3, 0x0,
		    &apps_rsc, 19200000, CLK_RPMH_APPS_RSC_STATE_MASK,
		    CLK_RPMH_APPS_RSC_AO_STATE_MASK);
```

即 `xo.lvl`（`bi_tcxo`，`valid_state_mask` = wake\|active\|sleep，见 `clk-rpmh.c:38-41`）与 `xo.lvl.ao`（`bi_tcxo_ao`，= wake\|active，**不含 sleep**）——两条 Linux clock 落在命令 DB 的同一个资源上。选它做样本的理由：它就是 C4-01 已收口的 `xo.lvl` 那一行，地址／slave／阶梯已被 0158～0161 四轮实机证明；而 `clk-rpmh.c` 的四张 SM8150 表（444/445、464/465、482/483、504/505）都把两者分别登记成 `RPMH_CXO_CLK` 与 `RPMH_CXO_CLK_A`，说明这对别名是参考树里每个 SoC 都在用的真实形态，不是为做这张卡拼出来的。

别名的差异只有一个字：普通别名 enable 时把 sleep 位一起置上，`_ao` 别名只置 wake\|active——那正是"唤醒期间要 XO、进了 sleep 就不投票"这类消费者的名字。本卡不实现按状态分开的低功耗票（C4 边界），所以这个字**只保存在描述里**，行里明写成 `sleep-difference-declared-not-voted`，不假造一条 sleep 票。

#### 聚合在这棵树里是什么

`clk_rpmh_aggregate_state()`（`clk-rpmh.c:239-245`）算的是**状态位的并集**：

```c
c->state = enable ? c->valid_state_mask : 0;
c->aggr_state = c->state | c->peer->state;
```

`clk_rpmh_send_aggregate_command()`（176-237）只对聚合值**发生变化**的那几位各发一条命令，数据字按该位取 `res_on_val` 或 `res_off_val`，发完把 `last_sent_aggr_state` 同时写到 peer 上。于是参考实现里"两个别名共享一个资源"的表现是：

- 先 enable `xo.lvl`：sleep／wake／active 三位都变，各一条命令；
- 再 enable `xo.lvl.ao`：它只能置 wake\|active，而这两位已被 peer 置上——**一条命令都不发**；
- 先 disable `xo.lvl`：sleep 位回 0（`_ao` 从没声明过它）→ 只发 sleep 那一条，active 位仍由 `_ao` 举着；
- 最后一个持有者放下，才轮到 active 位的翻转。

这棵树只实现 active 一位，所以上面四条投影过来就是一条**持有计数**规则：N 个别名句柄举着同一个资源 ⇒ 只有第一条命令；任何一个别名在别人还举着时撤回 ⇒ 不发命令、也不是错误；最后一个离开 ⇒ 一条带 off 梯级的命令。C4-02／C4-03 已经把"一条命令"的形状钉死（同字序、本槽完成位、fresh IRQ），本卡只加"要不要发"这一层判断，命令本身一个字没改。

#### 账本为什么在后端而不在 C1-05 的 provider 账本里

C1-05 的账本键是 **(controller, localID)**，它为"一个资源被多个消费者持有时只做一次转换"而设。本卡要表达的是"两个 localID 是同一个资源"，那是键**之上**的事实：用 provider 账本只能得到两个各转一次的条目，正好是本卡要禁止的两次命令。所以聚合放在知道这两个名字落在一个资源上的地方——后端 `IOQcomRPMhCC`：它持有厂商表（两行同一 `dbName`）、命令 DB 的答案（同一 `address`／`levels`）和通道身份（同一 client），只有它能把两个 localID 折成一条账。C1-05 的合同并未被绕过：资源层面仍然满足"一次转换服务所有持有者"，只是持有者计数记在别名维度上。

后端为此多一条结构：`IOQcomRpmAlias { vendor, localID, held, token, resolved }`，每个 localID 一条——**每个名字记的是"自己还有没有一条需求"，不是"有多少个句柄"**。这与厂商表同构：`struct clk_rpmh` 每个别名只有一个 `state` 位，句柄的引用计数在框架层（`clk_enable`／`clk_disable` 的 `prepare_count`），后端只负责那一位。所以 A 连开两次是再投一票（C4-02 的"第二次请求是第二张票"，记录被后一次替换），而不是把计数加到 2——否则一次被消费者忘掉的 `disable()` 就会把资源永久钉住。命令 DB 的答案（`desc`）仍由 `dbName` **只解析一次**后两行共用：两行同名，就不存在"两次解析得到两个答案"的分支，也就不写那个分支。"两个别名是一个资源"由源码层面的同一 `dbName` 保证，并被 fixture 逐字断言，而不是运行期再问一遍命令 DB。

#### 谁持票，谁发命令

- **注册**：节点声明主名 `sweet,rpmhcc-clock-name` 与别名 `sweet,rpmhcc-alias-name`；两个名字都要在厂商表里，别名还必须与主名不同。别名名字查不到 → `alias-unknown`；与主名相同 → `alias-equals-primary`（两者都只在 DT 层可达，因此本地可测）。
- **首持者**（`!fApplied || !otherHeld`）：走 C4-02 的整链（attach、encode、submit、完成位、ACK、回显比对），成功后 `alias.held=true`、`fApplied=true`，行文 `detail=first-holder`、`cast=vote`。
- **再持者**（`fApplied && otherHeld`）：**不碰通道**，`alias.held=true`、记下自己的 token，行文 `cast=none`、`detail=shares-held-vote`。这一步没有任何可失败的动作，所以恒返回成功——"别人的票已经在服务我的需求"是事实，不是降级。
- **非末位撤回**（`activeHolders()>1`）：只清掉本名字的记录，**不碰通道**，`cast=none`、`detail=still-held`，返回成功（不是 `no-held-vote`，也不是错误：该别名的需求确实被撤掉了，资源的票还该由别人举着）。
- **末位撤回**：走 C4-03 的整链（off 梯级、本槽完成、WITHDRAW ACK），**成功之后**才 `fApplied=false`、两个名字的记录都归零，行文 `cast=withdraw`、`detail=last-holder`。
- **拒绝词表**：撤回要求"本名字确实持有，且 token 与当初记下的相同，且资源确实有票"，否则 C4-03 的那句 `no-held-vote`（`NotPermitted`、`phase=encode`）。
- **失败口径不变**：投票失败 → 记录不落、行里 `result=<rc>`、`holders` 保持动作前的值；末位撤票失败 → 记录**保留**（C4-03 的"失败保留已知账本"），下一次撤票从头问；`uncertain` 照旧置 `fPoisoned`。
- **重复操作**：同一个名字连开两次 → 第二条 ACTIVE 命令（记录被替换，`holders` 不变，因此不新增聚合行）；连撤两次 → 第二次没有本方需求，`no-held-vote`。别人的票在时你自己连开两次，第二、三次都是"共享"，一条命令也没有。
- **自愈**：`withdrawController` 不调用 `disableClock`（C1 的既有边界：释放句柄不撤票），于是一个被消费者漏掉的 `disable()` 会留下一条陈旧记录——但下一次投票**替换**它而不是累加，资源不会因此被永久钉在"有人持有"上。

#### 行形状

新增／改形的行（其余行逐字不动，尤其 C4-01 的主名声明行与主名登记行）：

```
SWEET CLOCK: planID=C4 resource=cc3:0x2 clock=xo.lvl.ao phase=access result=0 role=alias alias-of=cc3:0x1 slave=3 address=0x30090 levels=4 offset=0 on=0x3 off=0 declared-hz=19200000 rate-source=declared readback=none
SWEET CLOCK: planID=C4 resource=cc3:0x2 clock=xo.lvl.ao phase=pair result=0 primary=cc3:0x1 address=0x30090 voted=active primary-states=active,wake-only,sleep alias-states=active,wake-only detail=sleep-difference-declared-not-voted
SWEET CLOCK: planID=C4 resource=cc3:0x2 consumer=rpmh phase=clock kind=3 halt=0 caps=0x302 parents=0 domain=0 access=0 pinned=1 alias-of=cc3:0x1
SWEET CLOCK: planID=C4 resource=rpmh phase=register result=0 controller=cc3:0x0 clocks=2 writes=0     （原 clocks=1）
SWEET CLOCK: planID=C4 resource=<cc3:0x1|cc3:0x2> clock=<主名|别名> phase=aggregate result=0 action=<enable|disable> address=0x30090 holders=<u> alias-held=<u> cast=<vote|withdraw|none> detail=<first-holder|shares-held-vote|still-held|last-holder>
```

配对行只写两张掩码与一个判词：`voted=active` 是本实现投的那一位，未被投的位是主名掩码减去 `active`，两张掩码已经写在那儿了，行尾那个 `detail=sleep-difference-declared-not-voted` 说的就是"差的这一位只声明、不投"。不再重复减法，是为了让这行留在控制台预算内（254 字节）：两掩码加判词已经 238 字节，再带一份 `unvoted-states=…` 就 269、越界，而真机最长行是 228。行里每个字段都被审计器逐字匹配，越界这一条由 `check_console_rows` 统一判处，不是靠人眼看。

`phase=aggregate` **每次真的改变了资源需求的 enable／disable 各一条**，印在整条动作之后：`holders` 是动作之后站在资源上的名字数（0、1 或 2），`alias-held` 是本次调用所在名字此刻是否在名单里，`cast` 是这次调用**有权**发的那条命令（判词由紧邻的 `submit`／`ack` 行给出），`result` 是这次调用的返回值。`detail` 四个词就是四个判定，与 `cast` 一一对应：`first-holder`→`vote`、`shares-held-vote`→`none`、`still-held`→`none`、`last-holder`→`withdraw`。同一个名字重复开启不改变 `holders`，因此不新增这一行——那时唯一的证据是第二条 `submit`／ACK。

能力位**不变**（仍是 `0x302`）：别名是结构，不是一种操作，两个 localID 报同一组位；这也让 C4-01／C4-02／C4-03 三份人格能凭"多一行 `phase=clock`／多一行 `phase=decode`"就把本轮环拒之门外。

#### 诊断消费者的配对块（C1 侧唯一改动）

`IOQcomClockInfo` 末尾加一个字段 `sharedWith`（同 controller 上与本时钟共享转换的 localID，0 = 不共享）。后端按 `dbName` 相同把两个 localID 互相填上，其余后端 memset 后自然是 0。diag 据此把这对时钟**成对**演示一次，而不是让两个探针各跑一遍单时钟舞（那样看到的是两次独立开启，恰好看不见共享边）：

1. 探针 `xo.lvl` 取到 `sharedWith=2` 后，再取一个 `xo.lvl.ao` 句柄；
2. `xo.lvl` 开启 → 首持者，一条 ACTIVE 命令（token 1）；
3. `xo.lvl.ao` 开启 → 再持者，无命令；
4. `xo.lvl` 撤回 → 非末位，无命令、无错误（卡面要求的" A 撤回后 B 仍有需求且无错误 disable"）；
5. `xo.lvl.ao` 撤回 → 末位，一条 off 梯级命令（token 2，聚合变化）；
6. `xo.lvl` 再开启 → 恢复本页起始的持票状态（token 3）；
7. 释放别名句柄，主名句柄留到本轮探针结束（与 C4-03 一样不回撤到 0，本页末尾仍只持一票）。

配对只做一次：后到的探针 `xo.lvl.ao` 自己那条 `enable()` 仍会执行（它是再持者，正好再证一次"共享开启不发命令"），但单时钟舞跳过并留一行 `phase=diag-pair detail=dance-covered`。配对过程留一行 `phase=diag-pair result=0 partner=… detail=aggregate-demonstrated`。

**别名被绑两次**：配对块开头取一个 `xo.lvl.ao` 句柄（`bind … token=15 bindings=15`），配对结束就释放；随后别名自己那条探针再取一个（`token=16`）。因此一行 `phase=bind` 在环上有三处 —— 主名探针一次、别名两次 —— 而 `probes` 数的是**被问过的时钟**（15），不是绑定次数（16）；`bindings=15` 是登记表里时钟的个数，每次绑定都印同一个数，因为它说的是"这次解析用的是整张表"。

统计口径**不变**：`votes`／`withdrawals` 数的是"被应用的句柄调用"（C4-03 起就是这样，0161 的 `votes=1` 对两条命令即为例证），物理命令条数由 `submit`／ACK 行给出。本轮 `votes=2`（`xo.lvl` 开启、`xo.lvl.ao` 开启）、`withdrawals=2`（前者非末位撤回、后者末位撤票），命令 3 条（两条 ACTIVE + 一条 WITHDRAW）；配对块的恢复开启与 C4-03 的恢复一样不计入 `votes`。

#### 本地检验

- **后端 fixture**（`tools/tests/test-mh2lm-rpmhcc-backend.py`）：新增别名段——两行 `rpmhClocks` 的 `dbName` 相同、`states` 位互为子集且只差 sleep；注册行 `clocks=2`；两条声明行与两条登记行逐字命中（主名两行与 C4-03 一字不差）；`phase=pair` 行逐字命中；**共享开启不发命令**（`requestClockVote` 计数不增、`cast=none detail=shares-held-vote`）；**非末位撤回不发命令且返回 0**；末位撤回才见 `kind=clock-withdraw … level=0` 与 `withdrawn=1`；A 撤回后 B 仍持有时 A 再撤 → `no-held-vote`；`localID=2` 的 `copyClockInfo`／`copyClockState`／`copyClockName` 各自成功且 `sharedWith` 互指；别名名字查不到／与主名相同 → `alias-unknown`／`alias-equals-primary` 且 `fRegistered` 仍为假；`stop` 不自作主张投票（行里 `applied` 如实报出停下时还有没有一条票站着，命令数不动）。
- **provider／diag fixture**：`probes` 14→15、`votes=2`、`withdrawals=2`、`detail=votes-applied`；配对块的两条 `phase=diag-pair` 行；`sharedWith` 为 0 的控制器（GCC／DispCC）行为逐字不变。
- **审计人格 `--c4-04`**（叠在 `--c4-03` 上）：两条 `clock` 行、两条 `access` 声明行、一条 `phase=pair`、六条 `phase=aggregate`（`holders` 轨迹 1,2,1,0,1,2：主名探针开启、配对块里别名开启／主名撤回／别名撤回／主名恢复、别名探针自己那次开启）、一条 `attach`、三条 `submit`／三条 ACK、两条 `enable`／两条 `disable`、两条 `phase=diag-pair`；要求 `cast=vote` 恰好是两条 `holders` 由 0 变 1 的行、`cast=withdraw` 恰好一条且 `holders` 归 0、`cast=none` 的三条没有对应的 `submit` 行（六行里两票、三静、一撤）；`detail` 与 `cast` 的对应表逐条校验；结尾 `diag-done … votes=2 … withdrawals=2 … probes=15`。`stop` 行**不进环**（本 boot 走不到后端 stop），由 fixture 判。生成器与自检放在 `scratch/artifact-0128/`（`make-rpmhalias-ring.py`、`selftest-rpmhalias-auditor.py`）。
- **人格隔离**：本轮环交 `--c4-03` 应在 `C4 clock: expected one exact row` 处拒（两行 `phase=clock`），交 `--c4-02` 同理；反向不变。

#### 交付时的预期（0162 打包前）

同一只 demo 档（`--clock-diag` 默认开）开机即跑，环上应看到**与上面顺序一致**的十五个探针，其中 `cc3` 两个探针之间夹着配对块：

- `xo.lvl` 开启（token 1，`applied=1`，`holders=1 cast=vote`），`xo.lvl.ao` 开启（`holders=2 cast=none`，无 `submit`）；
- `xo.lvl` 撤回（`result=0`、`cast=none`、无 `submit`、**无错误**，`holders=1`、行文 `detail=still-held`）；
- `xo.lvl.ao` 撤回（token 2，`withdrawn=1`，`holders=0 cast=withdraw`，末位）；
- `xo.lvl` 恢复（token 3，`applied=1`，`holders=1 cast=vote`）；
- `xo.lvl.ao` 自己那条探针的开启 → 再持者，`holders=2 cast=none`，无命令；
- 收尾 `votes=2 writes=0 withdrawals=2 controllers=4 probes=15`。六条聚合行的 `holders` 轨迹是 **1,2,1,0,1,2**：这个 1 回来后是第五行（恢复），不是第三行的重复；命令仍是三条（两条 ACTIVE + 一条 WITHDRAW），而 `votes=2` 数的是每个探针自己那条入场票，恢复开启与 C4-03 一样不计入。

`stop` 行本 boot 走不到（后端在主名探针结束时并不 stop），它由 fixture 判：`phase=stop … released=1 withdrawn=1 detached=1 applied=0`——停了也不投票。

判词边界照旧：整条链只证明 **AP 侧这一条票与其聚合变化**，不证明 XO 物理频率、不证明其他 master 的声明、也不证明 sleep 状态下这条资源的行为（那一位本卡没有实现，行里已写明它只是被声明）。

#### 实机结果（0162）

环文件 `logs/sweetlog-0162-0.bin`（`43e46754…`，4,198,400 B；`total=324244`、`seq=8`、3,944 行）。第 **1** 行就是启动 banner，全环一处 banner，末行是 SpringBoard 之后的收尾，一次启动的头尾都在——取环没有回卷。原样的环交 `--c2-03 --c4-04 --allow-baseline-drift` 第一次就 rc=0。

**预测的那十五个探针和它们之间那一段，逐行都在**（行号取自本环）：

| 行 | 内容 |
| --- | --- |
| 225／226／227 | 主名 `access`、别名 `access`（`role=alias alias-of=cc3:0x1`，223 B）、`phase=pair`（238 B） |
| 230／231／232 | 两条 `clock` 登记行（别名带 `alias-of=cc3:0x1`）、`resource=rpmh phase=register … clocks=2 writes=0` |
| 364 | `bind … token=14`（主名探针） |
| 366 → 367 → 371 → 372 | `encode kind=vote level=3 handle=14` → `attach client=2` → `dispatch kind=clock-vote token=1` → `submit token=1` |
| 375／376／380 | `IRQ: fresh ACTIVE completion` → 通道 `token=1 clock ACTIVE ACK … generation=1` → `ack … applied=1` |
| 381 | `aggregate action=enable holders=1 alias-held=1 cast=vote detail=first-holder` |
| 384 | `bind … token=15`（别名，配对块自己的句柄） |
| 385 | `aggregate action=enable holders=2 alias-held=1 cast=none detail=shares-held-vote` |
| 387／388 | `aggregate action=disable holders=1 alias-held=0 cast=none detail=still-held` → `disable … token=14`（`result=0`，无错误） |
| 389 → 390 → 391 | `encode kind=withdraw level=0 handle=15` → `dispatch kind=clock-withdraw token=2` → `submit token=2` |
| 392／393／394 | 第二条 `fresh ACTIVE completion` → `token=2 clock WITHDRAW ACK … level=0 generation=2` → `ack … withdrawn=1` |
| 395 | `aggregate action=disable holders=0 alias-held=0 cast=withdraw detail=last-holder` |
| 397 → 398 → 399 → 401／402 | 恢复那条票：`encode kind=vote handle=14` → `dispatch token=3` → `submit token=3` → 通道 `generation=3` → `ack applied=1` |
| 403 | `aggregate action=enable holders=1 alias-held=1 cast=vote detail=first-holder` |
| 405 | `diag-pair … partner=cc3:0x2 detail=aggregate-demonstrated` |
| 406 | `bind … token=16`（别名自己的探针，绑第二次） |
| 408／409／410 | `aggregate action=enable holders=2 alias-held=1 cast=none` → `enable … token=16 result=0` → `diag … token=16 caps=0x302 enable=0` |
| 411／412 | `diag-pair … partner=cc3 detail=dance-covered` → `diag-done … votes=2 writes=0 withdrawals=2 controllers=4 probes=15` |

**六条聚合行的 `holders` 轨迹是 1,2,1,0,1,2**，`cast` 依次 `vote,none,none,withdraw,vote,none`：命令 3 条（两条 ACTIVE + 一条 WITHDRAW），与三条 `submit`／三条 ACK 一一对应；中间三条一行命令都没发，正是本卡的断言——**再持者与非末位撤回不碰通道**。别名那条 `enable` 拿到的 `result=0` 不是"发了一条命令"，是"记了一笔、命令由前面那条持着的票代表"；主名第三行的 `disable` 返回 `0` 而 `holders` 仍是 1，同一句话的另一个方向。

**三处与预测不同，都是设备的真实形状，已写进审计器**：

1. **别名绑两次**（15／16）。预测里只写了一个别名句柄，实际是配对块开一个、探针再开一个。审计器因此要求：`phase=bind` 恰好 `len(expected)+1` 行、`bindings=15` 逐行成立、被绑两次的时钟集合只能是 `{(3,2)}`，而 `probes=15` 仍数时钟数。
2. **`dispatch` 在 `submit` 之前**。预测没规定两者次序（C4-02 起就没有），本环三条飞行一律先 `dispatch` 后 `submit`；审计器只要求四者（`dispatch`／`submit`／`IRQ`／通道 ACK）同窗口且 ACK 夹在 `submit` 与后端 `ack` 之间，不钉先后。
3. **`SWEET RPMH GROUP` 那三行只出现在第一条飞行里**（377～379：`selftest ncpt=16 ledger=20 limit=4`、`refuse kind=selftest-over count=5 limit=4`、`selftest count=5 limit=4 result=0xe00002c7`）。它是通道自测的每 boot 一条，落在第一次真正提交之后；后面两条飞行不再打。取窗口时这三行必须被排除，否则"四条说话人"的窗口就被撑破了。

**人格双向不兜底也验了**：0162 环交 `--c4-03` 在 `C4 register: expected one exact row, got 0` 处拒（两条 `phase=clock`），交 `--c4-02`／`--c4-01` 都在 `C4 clock: expected one exact row, got 0` 处拒；反过来 0158／0159／0161 三只环交 `--c4-04` 全部在 `phase=pair` 处拒（缺别名那一段）。一卡的锚只有它自己那一轮能命中。

**能力位与登记**：两条 `phase=clock` 都是 `caps=0x302`，两条 `diag` 行也是 `caps=0x302`（`enable=0`），与 C4-03 的 0161 同口径；`register` 行 `clocks=2 writes=0`。别名没有自己的能力位——它是结构，不是一种操作。

C4-04 到此在实机上收口：两个的名字共享同一页（`0x30090`），一条票的账本在后端、聚合只发一次命令、非末位撤回静默，别名多出来的那一行 `phase=clock`／`phase=decode`／`phase=aggregate` 就是本卡与前三张卡的全部区别。判词边界照旧：整条链只证明 **AP 侧这一条票与其聚合变化**，不证明 XO 物理频率、不证明其他 master 的声明、也不证明 sleep 状态下这条资源的行为。

#### 失败归属

- **alias-map**：两个名字是不是同一个资源、别名声明与解析——C4-04。
- **aggregate**：谁发命令、谁只计数、末位才撤回——C4-04。
- **context-admission**：`_ao` 的 sleep 位该不该有票、状态集边界——C4-05 起（本卡只声明不实现）。
- 命令本身的编码／完成判读仍归 C4-02／C4-03 与 C3-04 的事务合同。

### C4-05 为幂等 ACTIVE 状态增加 confirmed 去重

- **目标**：已确认且语义相同的状态请求无需重复发送。
- **前置**：C4-04、C3-07。
- **需求与边界**：仅对白名单幂等资源启用；key 含 channel／DRV、资源及 context，并保持完成要求。requested／pending／confirmed 分离；有序批次、控制位及 BCM commit 默认不参与此去重。
- **本地检验**：重复 confirmed 状态无新发送；重复 pending 不伪 ACK；超时后同值不命中 confirmed；不同状态集／通道不得串缓存。
- **实机检验**：合法同值请求两次，第二次记录 cache-hit 且 trigger 计数不增；改变值仍产生真实事务。
- **预期结果**：省略冗余状态写入，调用者仍取得确定完成来源。
- **失败归属**：C4-05 key／eligibility／confirmed-hit。

#### 去重放在受理之前（为什么在 `admit` 那一关）

C4-02 起，一次请求在通道里是三段：门禁、受理、完成。门禁看模式、隔离位、在飞命令、token 余量；受理之后请求才进队列、才有 `dispatch` 行、才写 TCS 那几个字、才等那一枚 fresh 中断。本卡要省的正是中间这一段，所以判断放在门禁里、`admit` 之前——命中时连队列条目都不生成，于是"没有 `dispatch`、没有 TCS 字、没有中断、没有新完成"不是事后把行藏起来，是那些事**确实没发生过**。放在 `admit` 之后做就晚了：那时命令已经在队列里，省下来的是日志而不是命令。

命中的代价仍然是一个 token。调用方要凭它查询，C3-07 的事务记录也要有一行可交代，所以 `++fNextToken` 照扣；省掉的是**飞行**——本槽命令、命令计数、中断、自己那一代 generation 一个都没有。这就是"完成"与"由一次写完成"的差别：状态是 `Complete`、`applied=1`、结构体的 `generation` 是 `0`，并用 `sourceToken` 指名是哪条命令供的这份状态，读的人不必只信行文就能分辨。

这里有两个 `generation`，别混成一个：**状态结构体**里的那个是 `0`，因为这一次请求没有自己的飞行；**环上那一行**印的却是 `source-token` 所指命令的那一代，与 `source-token` 成对读作"供出这份状态的是第几笔飞行"。行文若也印 0，读的人就无法把这行和它引用的那条 ACK 对上；而结构体若填那一代，调用方就会以为自己也飞过一次。

#### key 的四个字段与白名单

`SweetRPMhClockStateSame()` 比四样东西：**通道身份**（`fIdentityId`，不是 client 号——同一个 client 的两个句柄不是两个通道）、**资源地址**、**context**（`SweetRPMhContextActive`／`SweetRPMhContextSleep`；本卡只写 Active，`_ao` 的 sleep 位仍归 C4-05 之后的那张判词）、**梯级**（`levels` 索引，不是 mV）。请求方的 localID **不参与**：C4-04 之后两个名字可以落在同一个地址上，命中只认资源，不认是谁在问——但下一段接着管。

**白名单按 `op` 划，不按资源名划**：只有 `ClockVote` 与 `ClockWithdraw` 会去问缓存，有序批次、命令组、控制位与 BCM commit 一律走原路。那几类请求本身就带顺序，而"这个地址现在是这一级"这一句话复现不了顺序；把它们也接进来，省下的会是一条别人正等着的命令。拒绝也按同一把尺子：`kind` 不在白名单里，`offerClockHit()` 直接 `NotFound`，等于没问过。

**只有持票的那个名字能被缓存答复**。再加一道持票检查：`fClockHeldClient` 必须是这个 client 自己的 id，地址与梯级也要对得上。否则两个名字会借一次命中凭空多出第二份需求，而通道其实只持着一张票——那正是 C4-04 用聚合挡掉的东西，不能从缓存这一侧放回来。对不上就退回原路，原路由 C4-03 的 `no-held-vote`／地址已被别人载着来拒。

#### requested／pending／confirmed 三分，与三条边界

- **requested**（调用方这一次要什么）从不落账：门禁只拿它跟 confirmed 比，比完就丢。所以"重复请求"不需要一个请求队列去去重。
- **pending**（已有命令在飞）不能被答复。在飞那条命令正要改的正是这个地址，此时按旧记录回一句"已应用"就是把一件正在被推翻的事说成事实。于是门禁先看 `(fBusy&&fClockRequest)||fQueue.depth()`，命中不了就**明说**：`clock cache-refused … detail=channel-busy`，返回 `Busy`，一个 token 都不发。这条行是"未答复"的证据，不是失败——调用方后来重新问，那时候要么命中、要么发一条真命令。
- **confirmed**（这一页最后一次**由完成证明**的状态）只有三个写者：完成时 `confirmClockState()` 写它；同一地址的命令不再完成时 `dropClockConfirmation()` 清它；命中**不刷新**它。第三条最要紧：一次命中不产生新的完成源，所以第二次、第三次命中指名的仍是原来那条命令，审计器因此可以要求 `source-token` 始终早于命中 token、且该命令确实完成过，并要求行上的 `generation` 与那条命令的 generation 逐字相等——两个字段是一处引用，不是两次主张。
- **不属于这三个字的两种回答**：模式不对 `NotPermitted`、隔离位 `NotReady`、token 用尽 `NoResources`——都放在命中判定**之后**，因为"这是什么状态"先于"能不能办"；而畸形撤回（`clockValue` 不是描述体第一级）在**问缓存之前**就 `BadArgument`，与 C4-03 的入口口径一致。

#### 记录什么时候被替换、什么时候被丢弃

一个地址一条记录，不是一本缓存表。换梯级的完成会打印 `clock cache-miss … confirmed-level=<旧的>` 再覆盖它——这一行是"同值才是命中"的另一半：改了值仍然是真事务，改动有多大、旧值是什么，都写在行上。丢弃只有一个理由：命令已经发出去却不再完成（超时或失败），此时这一页不知道阵列收到了没有，于是 `confirmed-dropped … detail=vote-not-completed|withdraw-not-completed` 把记录清空，此后本 boot 同值请求一律被隔离位挡在门外（`NotReady`），不重试、不复位、也不再声称任何状态。C4-03 的 `fPoisoned` 是唯一机制，本卡没有第二套。

**记录被丢弃之后不会有"同值命中"**：这是本卡的第四条本地检验，验的正是"软件不拿旧账冒充新证据"。

#### 行形状

| 行 | 何时 | 说什么 |
|---|---|---|
| `token=%llu clock cache-hit kind=vote address=%#x level=%u source-token=%llu generation=%llu; same confirmed state, no command sent` | 门禁命中 | 命中的 token、是投票还是撤回、资源与梯级、供出这份状态的那条命令、以及**它**的那一代（与 `source-token` 成对，不是新的飞行） |
| `planID=C4 … phase=ack result=0 token=%llu source-token=%llu applied=1 address=%#x level=%u verdict=cache-hit; confirmed state reused, no command sent` | 后端看到 `cached` | 后端自己的那一半：编码检查照做（地址与梯级仍要比对），`phase=submit` **不打印**，因为确实没有受理 |
| `token=%llu clock cache-miss address=%#x level=%u confirmed-level=%u; state changed, command issued` | 完成改了梯级 | 旧值是什么；本行总是跟在同一 token 的通道 ACK 之后 |
| `token=%llu clock confirmed-dropped address=%#x level=%u detail=%s; last acknowledged state no longer claimed` | 命令不再完成 | 这一页不再替旧值说话 |
| `clock cache-refused kind=%s address=%#x level=%u detail=channel-busy; not answered as applied while another command is in flight` | 在飞 | 明确"未答复"，不冒充已应用 |

后端那一侧还有两个字：`phase=encode` 在命中时**照旧打印**（编码是"这一次请求要的是哪一级"，与发不发命令无关），`phase=submit` 只在非命中时打印。聚合行不因命中新增：`alias.held` 已经为真时，这次请求要表达的"这个名字还有需求"账上已经有了，`cast` 不动。

#### 判词边界（一次命中证明什么，不证明什么）

只证明**这一条通道自己确认过、且此刻没有在飞命令推翻它**的那个状态。不证明阵列当前真的持着这个值：别的 master、一次复位、一条本页看不见的写入，都会让记录过期而这里毫无察觉。也不证明物理频率，更不证明 `_ao` 那个 sleep 位该不该有票（那是本卡之后的事）。所以行文说 "same confirmed state, no command sent"，而不是 "state applied"——前者是本页的账，后者是硬件的事实。

#### 本地检验

四件事分开证，因为一条单线程的环证不了并发：

1. **重复 confirmed 无新发送**——引擎 fixture 数写入：命中前后 store 序列为空、`fBusy` 与飞行记录为空、`fCommandCount` 不变、mint 的 token 递增而 `sourceToken` 指向原命令；后端 fixture 钉 `verdict=cache-hit` 那一行逐字、`phase=submit` 缺席；环上追加一条断言：命中的 token 不出现在任何 `dispatch`／`submit`／通道 ACK 里。
2. **重复 pending 不伪 ACK**——只有 fixture 能证。在飞时同值请求得 `Busy`、`cache-refused` 行、零 token、零写入，随后那条命令完成，账本按完成值更新。
3. **超时后同值不命中**——fixture：命令不完成 → `confirmed-dropped` → 记录清空且隔离位落下 → 同值请求 `NotReady` 且零写入。
4. **不同状态集／通道不串缓存**——环上两条 miss（同一地址换梯级）＋ fixture（另一个地址、另一个 client 的两个句柄）各自不命中。

#### 交付时的预期（0163 打包前）

实机环上应该只多出这些：一条 `clock cache-hit`（诊断消费者对主名的那一次重问——`repeats=2` 数的是**问了几次**，其中别名那次根本到不了通道，被 C4-04 的共享规则答在通道之外，所以命中只有一条）、每条 miss 两行（撤回 `level=0` 与重投 `level=3` 各一条），以及后端那条 `verdict=cache-hit`。`phase=submit` 仍是三条，`votes=2 writes=0 withdrawals=2 controls=4 probes=15` 与 0162 逐项相同，收尾行只在末尾多一个 `repeats=2`。工具链上没有新属性：设备树与 0162 逐字节相同，动的只有内核。

#### 实机结果（0163）

环文件 `logs/sweetlog-0163-0.bin`（`41f3d4ef…`，4,198,400 B；`total=330377`、`seq=8`、4,019 行，不回卷）。原样的环交 `--c2-03 --c4-05 --allow-baseline-drift` rc=0——但**第一次跑就红了一处**，红的不是设备而是我的判据，见下面"一处预测错在判据不在设备"。

**交付时预测的那几行，一条不多一条不少**（行号取自本环）：

| 行 | 内容 |
| --- | --- |
| 379 → 380 → 384 | 第一条飞行：`dispatch token=1` → `submit` → 通道 `ACTIVE ACK level=3 generation=1` |
| 389 | `aggregate action=enable holders=1 alias-held=1 cast=vote detail=first-holder`——命中的前提就在这一行，账上已经持有 |
| 392 | 主名的**重问**：`encode kind=vote level=3 handle=14`（照旧打印，编码是"这次要哪一级"，与发不发命令无关） |
| 393 | `token=2 clock cache-hit kind=vote address=0x30090 level=3 source-token=1 generation=1; same confirmed state, no command sent` |
| 394 | `phase=ack result=0 token=2 source-token=1 applied=1 … verdict=cache-hit`——后端那一半 |
| 395 | 紧跟的一行是 `enable token=14`，**中间没有聚合行**：命中不动账 |
| 401 → 403 → 405／406 | 别名撤回：`encode kind=withdraw level=0` → `submit token=3` → `WITHDRAW ACK generation=2` → `cache-miss level=0 confirmed-level=3` |
| 410 → 412 → 414／415 | 重投：`encode kind=vote level=3` → `submit token=4` → `ACTIVE ACK generation=3` → `cache-miss level=3 confirmed-level=0` |
| 422／425 | 别名自己的重问：`aggregate … cast=none detail=shares-held-vote`（持票中）→ `enable token=16`，**没有 encode、没有命中行**——它被 C4-04 的共享规则答在通道之外，正如预测 |
| 427 | `diag-done … votes=2 writes=0 withdrawals=2 controllers=4 probes=15 repeats=2` |

计数上，本卡只动了一个数字而没动任何别的：`phase=encode` 4 条（两次首发 + 两次重问），`phase=submit` 仍是 3 条，通道 ACK 3 条，`phase=ack` **4** 条——第四条就是那次命中，`ack` 比 `submit` 多一正是"答复了但没有受理"的算术形状。聚合仍是 6 条，`holders` 轨迹 1,2,1,0,1,2、`cast` 依次 `vote,none,none,withdraw,vote,none`，与 0162 逐字相同：**一次命中一个新账都没有**。`cache-refused` 与 `confirmed-dropped` 零行，正如这条单线程的列举所应有的。收尾行只在末尾多了 `repeats=2`。

**一处预测错在判据不在设备**：我原来写的是"命中行 `generation=0`，0 就是没有飞行"。设备印的是 `generation=1`——与 `source-token=1` 成对，指的是**供出状态的那条命令**是第 1 笔飞行。两个 `generation` 不是同一个字段：结构体的那个确实是 0（`SweetClockVoteStatus` 的注释这么写的，也没有变），环上那一行印的是引用对象的那一代。行文印 0 会让这行和它引用的 ACK 对不上，所以设备是对的。跟着改了三处：审计器把判据从"等于 0"换成"等于 `source-token` 所指命令的 generation，且那条命令确实完成过"，合成环的命中行与自检期望一并改成引用世代，本文的行形状表与判词边界也改了。改完 33 例自检（2 正 31 负）仍是 0 错、8 项旗标检查全过，实环 rc=0。

**人格双向不兜底**：0162／0161／0159 三只环交 `--c4-05` 全部在 `C4-05 misses` 处拒（缺那两条 miss，也就是缺本卡的重复段）；0163 环交 `--c4-04` 在 `重复被当成多出来的行` 处拒；交 `--c2-03`／`--c3-08` 则在人格解析处直接拒绝。一卡的锚只有它自己那一轮命中。

C4-05 到此在实机上收口：一条已确认的状态被第二次问到时由记录答复，token 照扣但**飞行、命令计数、中断、自己那一代全部没发生**，账本与聚合一行不动，判词只落在"这一条通道自己确认过"上——阵列是否真持着它、XO 的物理频率、`_ao` 的 sleep 位该不该有票，都不是这一次命中能说的话。

#### 失败归属

- **confirmed-hit**：命中该不该发生、命中行的 token／`source-token`／`generation`／`applied` 是否自洽、"没有发命令"是否成立——C4-05。
- **key**：通道身份、地址、context、梯级四个字段谁填、什么时候刷新——C4-05；记录被丢弃的时机与 `_ao` 的 sleep 上下文归 C4-05 之后的判词。
- **eligibility**：哪些 `op` 参与去重、哪些一律走原路——C4-05。
- **聚合没有因命中新增一行**——C4-04 的规则，本卡只负责不去动它。
- 通道自身的编码、完成判读与一次提交的原子性仍是 C4-02／C4-03 与 C3-04 的事务合同。

### C4-06 增加单通道缓存失效操作

- **目标**：channel epoch 失效后，旧 confirmed 状态不再被用于省略请求。
- **前置**：C4-05。
- **需求与边界**：先提供受控失效入口，仅使对应通道的传输确认缓存变 unknown；保留消费者需求，不自动重投或撤票。真实掉电恢复另在 C8 实现。
- **本地检验**：失效前后同值请求、另一通道隔离、在途 generation 不能被新 epoch 误完成。
- **实机检验**：无硬件掉电的显式诊断失效后，同值合法请求重新产生 trigger／ACK，另一通道缓存不变。
- **预期结果**：失效语义可验；不把软件失效测试当成硬件掉电恢复。
- **失败归属**：C4-06 invalidate／epoch／resubmit。

#### 为什么清掉记录还不够：一次会被下一条完成推翻的清空

C4-05 的记录只有三个写者：完成时写、命令不再完成时丢、命中不刷新。本卡要的第四件事——"这一页现在不知道这个资源是什么了"——不能只是第三个写者的反面。**清空是这一页的动作，完成是硬件回来的消息，两者不在同一条时间线上。**清掉之后，那条早已受理、正在飞的命令照样会完成；它一完成就按 C4-05 的规则写记录——于是"我不知道"只成立到下一次完成之前。失效若只做清空，一条在途命令就能把它撤销，而撤销它的正是失效要防的东西：一份从旧纪元来的证据。

所以失效不是一次擦写，而是**一次纪元切换**。通道带一个 `fClockEpoch`，每条时钟命令被受理时把当时那一代记进 `fClockFlightEpoch`；完成时先问"我这一代还是当前那一代吗"，不是就打印 `clock epoch-stale … flight-epoch=%u epoch=%u`，把完成**当成它自己的结果**交还调用方（ACK 与持票都留着），但不写记录。两个数在 `start()` 里都从 1 起——0 不是纪元，是"这一页还从来没有过一个"。

#### 擦掉，而不是盖一个旧戳

也可以留着条目、只把它的纪元盖旧，让每个读者自己比一次。这里没有那样做：`fClockConfirmed*` 的读者不止一个，凡是忘掉再比一次的地方，就是将来某天会省掉一条命令的地方；而"不知道"是关于记录的**事实**，不只是关于它的**年龄**。所以失效把七个字段一并清零（`Valid`／`Drv`／`Address`／`Context`／`Level`／`Token`／`Generation`），此后任何比较都读不到旧值；纪元只负责擦不掉的那一件事——在途的那一条。这与 C4-05 的"命中不刷新"是同一把尺子的两面：记录只在被完成证明时才前进，只在被证明不再成立时才后退。

#### 失效不是撤票

`fClockHeld*` 一个字节都不动：那是这一页替客户端记下的**需求**，而失效说的是**传输**（这个资源现在是什么，这一页不知道了）。两件事都真实，且不互相改写，所以行上把它们并排印出来——`held=%u` 是清完之后仍在的持票（通道仍持票时为 1），`detail=%s` 是调用方给的理由（本卡只有 `explicit`）。不投、不撤、不重发：纪元那句话不是替调用方做的决定；重投是调用方的下一次请求，撤票是 C4-03 的 `disable`，两者都不能由一次失效代劳。真正的掉电恢复（阵列真丢了写入、或整条 RSC 复位）是 C8 的题目，这里一次都不许拿软件的纪元去顶它。

#### 受控入口：没有地址，只有一条通道

入口分三层，每层只回答一个问题：

- `IOQcomClockHandle::invalidateCache(unsigned *epoch)`——**这是哪个控制器的缓存**。先 `*epoch=0`（被拒绝时不许漏出一个旧纪元），再走 `enable`／`disable` 同一条路 `retainController(fController,fGeneration,…)`：句柄的 provider 停了或被顶掉了，它就无权失效别人的缓存。
- `IOQcomClockController::invalidateCache(unsigned *)`——默认 `kIOReturnUnsupported`。**没有确认缓存的控制器明说自己没有**，而不是假装成功：GCC、DISPCC 这些后端本就不缓存传输确认，让它们回 Success 只会让环上多一条"失效成功"的假话。
- `IOQcomRPMhCC::invalidateCache(unsigned *)`——转发给**它投票的那一条通道**。调用里不带地址、不带 client、不带 localID：失效是关于通道自己的传输记忆，不是关于某个人的需求，所以门禁里它在**客户端表之前**就被回答（放到客户端表之后会被 `NotFound` 挡掉，那是入口位置的事故，不是语义选择），也不碰任何 client 的 `clockStatus`。

`epoch` 出参是这次失效之后的纪元；拒绝路径（`NotReady`／`Unsupported`）一律是 0，读的人凭"epoch 是不是 0"就知道有没有真的发生过。

#### "另一通道"在本机是什么

SM8150 上时钟只有一条 `SweetRPMh` 通道，本卡不改这一点：`xo.lvl` 与 `xo.lvl.ao` 是同一个资源页的两个**名字**（C4-04），不是两条通道。所以"另一通道缓存不变"在本机只能这样证：

- 环上失效行只有一条，位置在主名的重问之后、成对块之前；别名在同一个窗口里的行（`phase=clock`、`aggregate … shares-held-vote`、`enable`）既没有 `clock cache-invalidated` 也没有 `phase=invalidate`——别名那条路在持票时根本到不了通道，C4-04 就把话答在通道之外了，失效连见都见不到它。
- 键上的隔离由 resources fixture 证：`fIdentityId` 进 key，同一个 client 的两个句柄、两个地址、两个 context 都不互相命中。而失效是**整条通道一个纪元**、不是按地址清——这正好把"指定通道"的粒度说清楚：它清的是这条通道的传输确认，不是某一页。

#### 行形状

| 行 | 何时 | 说什么 |
|---|---|---|
| `clock cache-invalidated epoch=%u->%u had=%s held=%u detail=%s; transport confirmation unknown, demand untouched` | 失效真正发生 | 前后两代、被擦掉的梯级（`level-N`，本来就没有时是 `none`）、仍在的持票、调用方给的理由 |
| `planID=C4 … clock=%s phase=invalidate result=%d epoch=%u detail=explicit; confirmed state unknown, demand untouched` | 诊断收到返回 | 后端把结果交回调用方的这一半；`result` 非 0 时不往下问，`epoch` 为 0 |
| `token=%llu clock epoch-stale kind=%s address=%#x level=%u flight-epoch=%u epoch=%u; own completion kept, not cached` | 在途命令越代完成 | 保住自己的完成、不进记录；两个纪元都在行上 |
| `… phase=diag-done … repeats=%u invalidations=%u reattempts=%u` | 列举收尾 | 问了几次、失效了几次、因失效被重新受理了几次 |

命中行、miss 行、`cache-refused`、`confirmed-dropped` 一个字都没动——本卡没有改动 C4-05 的任何一行形状。

#### 判词边界（一次失效证明什么，不证明什么）

只证明**这一页不再拿旧记录去省命令**：此后的同值请求必须被受理、被触发、拿到一条新的 ACK。不证明阵列忘了那个值（很可能还持着它），不证明别的 master 的看法，更不证明复位或掉电之后的重建——那是 C8。所以行文说 `transport confirmation unknown, demand untouched`，而不是 "cache cleared and vote re-established"：前者两件事都精确，后者两件都不对。

#### 本地检验

三件事各自独立证，因为它们落在三个不同的层：

1. **失效前后同值请求**——引擎 fixture 的 I 段（`/* I: an era that turns under the record (C4-06) */`）：同值重问在失效前命中、失效后不再命中，mint 的 token 继续递增而飞行记录重新出现。后端 fixture 按环的形状钉 `phase=invalidate` 行与 `clock cache-invalidated` 行、重投的 `submit`／ACK／`verdict=complete`，并钉"重投那条命令**没有** miss 行"——记录已空，没有旧梯级可指名，这是本卡与"换梯级"最容易混淆的地方。
2. **另一通道隔离**——resources fixture 的键（`fIdentityId`／地址／context／梯级）加两条负例：没有缓存的控制器回 `Unsupported`、`epoch` 保持 0、环上不出现 `phase=invalidate`；provider 停掉之后同一个句柄回 `NotReady`、`epoch` 仍是 0。
3. **在途 generation 不能被新纪元误完成**——引擎 fixture 把飞行纪元改旧之后再让它完成：状态结构体里的 generation 仍是它自己那一代，记录仍为空，`epoch-stale` 行逐字出现。这条证的是"完成属于它开始的那一代"，不是"完成被丢弃"——行文写的就是 `own completion kept, not cached`。

环上是第四件事：纪元只转一次（`epoch=2`，且 `after==before+1`），审计器见到第二条失效行直接报错；正确的一次 boot 里 `epoch-stale` 应该是零行，那条行由 fixture 用伪造的飞行纪元证。

#### 交付时的预期（0164 打包前）

列举里多一段，而不是多一条无人认领的命令：主名先投票（token 1）→ C4-05 的重问命中（token 2）→ `planID=C4 … phase=invalidate result=0 epoch=2` 与通道的 `clock cache-invalidated epoch=1->2 had=level-3 held=1 detail=explicit` → 同一个值再问一次，这一次是**真命令**：`encode`、`dispatch`、`submit`（token 3）、通道 `ACTIVE ACK level=3 generation=2`、句柄 `phase=enable`，**没有 miss 行**（记录已空，没有旧梯级可比）→ 成对块照旧（别名撤回 `WITHDRAW ACK … level=0 generation=3`、回投 `ACTIVE ACK level=3 generation=4`，两条 miss 各一）。计数：`phase=encode` 5、`phase=submit` 4、通道 ACK 4、`phase=ack` 5（第四条是那次命中）、聚合仍 6 行且 `holders` 轨迹 1,2,1,0,1,2 与 0163 逐字相同、`epoch-stale` 零行，收尾行 `votes=2 writes=0 withdrawals=2 controllers=4 probes=15 repeats=2 invalidations=1 reattempts=1`。工具链不新增属性：设备树与 0163 逐字节相同，动的只有内核。

#### 实机结果（0164）

环文件 `logs/sweetlog-0164-0.bin`（`7bfeb8a5…`，4,198,400 B；`total=331265`、`seq=8`、4,000 行，不回卷，`nul=0`、`replacement=0`）。原样的环交 `--c2-03 --c4-06 --allow-baseline-drift` **第一次就 rc=0**，没有返工判据。时钟行 131 条（0163 是 126），`warn` 4、`err` 0，与合成环的 131 条逐项同形。收尾行 194 B（0163 的同一行 165 B，这次长 29 B，正好是 ` invalidations=1 reattempts=1`），本环最长的一行仍是 238 B 的成对行——两条新行都远在 254 B 之内。

**交付时预测的那几行，一条不多一条不少**（行号取自本环）：

| 行 | 内容 |
| --- | --- |
| 384 → 388 | 第一条飞行：通道 `ACTIVE ACK level=3 generation=1` → `phase=ack … verdict=complete` |
| 389 | `aggregate action=enable holders=1 alias-held=1 cast=vote detail=first-holder`——命中的前提还在这行上 |
| 392 → 393 → 394 | C4-05 的重问命中：`encode kind=vote level=3` → `token=2 clock cache-hit … source-token=1 generation=1; same confirmed state, no command sent` → `phase=ack … verdict=cache-hit` |
| 395 | 紧跟的是 `enable token=14`，**中间没有聚合行**：命中不动账（0163 的老规矩没变） |
| 396 | 通道：`clock cache-invalidated epoch=1->2 had=level-3 held=1 detail=explicit; transport confirmation unknown, demand untouched` |
| 397 | 调用方那一半：`phase=invalidate result=0 epoch=2 detail=explicit; confirmed state unknown, demand untouched` |
| 398 → 399 → 400 → 402 → 403 | 同值**再问**，这一次是真命令：`encode` → `dispatch kind=clock-vote token=3` → `submit` → `ACTIVE ACK level=3 generation=2` → `phase=ack … verdict=complete`；403 前面**没有 miss 行** |
| 406 | 别名的重问：`aggregate … holders=2 alias-held=1 cast=none detail=shares-held-vote`，通道一行都没见着它 |
| 408 | 主名撤票之前：`aggregate action=disable holders=1 cast=none detail=still-held` |
| 410 → 414 → 415 | 别名撤回：`encode kind=withdraw level=0` → `WITHDRAW ACK level=0 generation=3` → `cache-miss level=0 confirmed-level=3` |
| 417 | 最后一个持票者撤走：`aggregate action=disable holders=0 cast=withdraw detail=last-holder` |
| 419 → 423 → 424 | 回投：`encode kind=vote level=3` → `ACTIVE ACK level=3 generation=4` → `cache-miss level=3 confirmed-level=0` |
| 426 | `aggregate action=enable holders=1 cast=vote detail=first-holder` |
| 436 | `diag-done … votes=2 writes=0 withdrawals=2 controllers=4 probes=15 repeats=2 invalidations=1 reattempts=1` |

计数与预测逐项相同：`phase=encode` 5 条（首发、命中那次的重问、失效后的再问、撤票、回投各一），`phase=submit` 4 条，通道 ACK 4 条（`generation` 1,2,3,4），`phase=ack` **5** 条——与 C4-05 一样的算术形状：`ack` 比 `submit` 多一，多出来的正是那次命中。聚合仍 6 行，`holders` 轨迹 1,2,1,0,1,2、`cast` 依次 `vote,none,none,withdraw,vote,none`，与 0162／0163 逐字相同：**一次失效一个新账都没有**。`cache-hit` 1、`cache-miss` 2、`phase=invalidate` 1、`epoch-stale` **0**、`cache-refused` 0、`confirmed-dropped` 0。纪元只转一次且 `after==before+1`（1→2），审计器见到第二条失效行会直接报错。

**设备这一次证到的是"重新变成命令"这一步**：失效之后同值请求没有命中、也没有被判成"换梯级"，它被重新受理并拿到新的一代（`generation=2` 严格大于命中引用的 `generation=1`）。反过来，402 之前那条 `generation=1` 的完成并没有被 396 的纪元抹掉——它早已交回调用方，只是不再被当成可答复的状态。两件只在主机上能证的事说清楚：**在途越代**（在飞的命令在失效之后完成、打 `epoch-stale` 且不进记录）与**另一通道隔离**（同地址换 context／换 client 不互相命中）本机的单线程列举造不出来，由引擎 fixture 的 I 段与 resources fixture 的键证；设备上对应的观察是别名那条路在持票时根本到不了通道（406 行），失效行只出现在主名窗口（396 一条），且它清的是**整条通道**的纪元而不是某一页。

**人格双向不兜底**：0163／0162 两只环交 `--c4-06` 都在收尾行处拒——四计数器的收尾行不满足本卡的五计数器形状，C4-06 的判据不接受一只没有失效段的环；0164 环交 `--c4-05` 则在第 396 行拒（`C4-06 rows require --c4-06`）。一卡的锚只有它自己那一轮。

C4-06 到此在实机上收口：一次显式失效之后，同一个值再问一次是**一条真命令**（受理、触发、新 ACK、更大的一代），而需求、持票、账本与聚合一个字节没动。它证明的是"这一页不再拿旧记录去省命令"，不证明阵列忘了那个值，也不证明掉电之后还能重建成什么样——那两句话留给 C8。

#### 失败归属

- **invalidate**：入口该不该被接受、失效有没有真的发生、行上的前后纪元与 `had=`／`held=` 是否自洽——C4-06。
- **epoch**：纪元何时转、谁读它、`epoch-stale` 该不该出现、状态结构体的 generation 有没有被改写——C4-06。
- **resubmit**：失效之后的同值请求是不是一条真命令（`dispatch`／`submit`／新 ACK／更大的一代）、有没有被记录误答成 `cache-hit`——C4-06；入口位置造成的 `NotFound` 归本卡的入口实现，不归调用方。
- 记录本身的写入、替换与丢弃仍是 C4-05；聚合与共享仍是 C4-04；通道编码、完成判读与一次提交的原子性仍是 C4-02／C4-03 与 C3-04 的事务合同。
- 掉电之后的恢复不在本卡：C8。

### C4-07 迁移一个现有 VRM rail 的资源语义

- **目标**：让一个已用 rail 的聚合／编码归属 VRM 客户端，继续使用公共 channel。
- **前置**：C3-02／04／08；原 rail 的合法票与保护规则可复查。
- **需求与边界**：只迁移一个 rail，保留原 typed 接口、限制、供电 fence、共享用户保护及命令顺序；其余 rail 仍走兼容语义层。换第二种 VRM 类型需另卡。
- **本地检验**：新旧聚合值和命令轨迹一致；非法电压／最后撤票／部分失败规则不弱化。
- **实机检验**：该 rail 一次现有自然合法请求走新客户端并 ACK，其他 rail 仍由原语义层处理；不靠实际关掉共享 rail 证明迁移。
- **预期结果**：一条供电资源可迁移；没有新增电压策略。
- **失败归属**：C4-07 aggregation／encoding／fence；TCS 错误保留底层 phase。

#### 为什么是 ldoc3

四条 rail 里，只有这一条同时满足本卡要的四件事，且不需要本卡去造一个请求：

| rail | 名字 | 限 | 阈值 | handoff | 谁在投 |
| --- | --- | --- | --- | --- | --- |
| `SweetRailVDDI` | ldoa14 | 1800..1880 | 10000 | 0 | 面板链 |
| `SweetRailVPNL` | ldoa17 | 2856..3008 | 1 | 0 | 面板链 |
| **`SweetRailHost`** | **ldoc3** | **1200..1200** | **1** | **1** | **MDSS 托管链，每次启动自然投** |
| `SweetRailPHY` | ldoa5 | 880..880 | 1 | 1 | 显示 PHY |

- **它每次启动都被投**：MDSS 那条托管链开机就会为一屏 1200 mV 投一票，所以实机检验不需要新请求、也不需要改调用方——"该 rail 一次现有自然合法请求"这句话才有东西可指。
- **它不是面板的那两条**：面板供电 fence 只落在 `ldoa14`／`ldoa17` 上。迁移 `ldoc3` 让"wiring 换人"和"fence 那条路"互不重叠，一次失败能归到一边。
- **它的手递规则是真的**：`lastDisableRequiresHandoff=1`，最后一张票不能靠撤票把 rail 关掉。本卡要的"最后撤票规则不弱化"因此有一条可执行的拒绝规则可查，而不是只能靠"没人这么干"来保证。
- **下限等于上限**：`min==max==1200`，唯一的自由度是 mode 字和 enable 位，轨迹好认；聚合的 floor 不可能被别家的票抬高，也就不需要一个电压策略来兜。

选它就意味着：本卡**不**拿关掉共享 rail 当证据。真关一次 `ldoc3` 会连带 UFS／USB，那既不是本卡的题目（C8），也会让一条原本只该证明"归属搬家"的卡变成一次供电实验。

#### 客户端是一个普通对象，不是 IOService

`IOQcomRPMhVRM` 是纯 C++ 类：`start()` 里 `new`、`free()` 里 `delete`，没有 `IOService`、没有 workloop、没有锁、不碰寄存器、不映射内存、不分配内存。它只做两件纯事——**算聚合**、**编命令**——外加一本自己记得的账。

它也不是一个"门"（door）。通道在四个固定时刻问四句话，顺序由通道决定：

| 时刻 | 问什么 | 谁调用 |
| --- | --- | --- |
| 受理 | 这一票该不该被接受（`veto`，只出判词） | `validate()` 在发 token 之前 |
| 派发 | 这一票要写哪几个字（`encode`，出地址／值／条数） | `launchRailProgram()` |
| 完成 | 这次飞行算不算数（`retire`，只有 ACK 才落账） | `finish()` |
| 退出 | 这个消费者不在了（`forget`） | `detachClient()` |

这四句话全部在通道的同一个工作线程上发生，所以客户端自己不需要锁——如果它自带线程或回调，它就会变成第二个写 MMIO 的人，也会多一套生命周期要解释。这是本卡最愿意写进文档的一条取舍：**迁移的是语义，不是执行权**。

#### 账本在哪一边

迁移之后，这条 rail 的账**只**在客户端里：

- 客户端：`fVotes[8]`／`fHeld[8]`／`fOwned`／`fAggregate`。八个槽就是通道的八个客户端槽，同一套编号。
- 通道：`fClients[].status` 仍然由通道写（两个路径都用它发布每客户端状态），`fAggregate[Host]`／`fOwned[Host]`／`fClients[].votes[Host]` 从此**一个字节都不写**。剩下三条 rail 照旧全在通道里。
- 被 `forget()` 过的槽贡献为零，`holds()` 只认"持票且票是使能"——一条投过"关"的槽不会因为记账残留而把消费者钉在 detach 上。

账本分开而不共用，是因为"谁决定"和"谁记载"必须是同一个对象：如果两边各记一半，环上那行 `client=vrm` 就只能证明写行的人是谁，证明不了做决定的是谁。

#### 折叠：谁替谁说话

客户端折叠的规则与原语义层逐字相同，只是写在自己的账上：

- **调用方的提案替它自己的槽说话**：账本记的是"已经完成过的票"，第一票还没完成，所以不能从账本里读自己。
- 其余槽只贡献**已落账**的票（`fHeld[i]`）；没有投过的槽既不加下限也不加负载。
- 使能的票按 **max-of-mins / min-of-maxes** 折叠，负载相加；有任意一张使能，聚合就是使能。
- 负载和超过 32 位 → 按 `aggregate-order` 拒（这是这条 rail 唯一会溢出的数）。
- 下限按 8 mV 网格从 `info->minMV` 起向上取整；取整后越过上限 → `floor-unrepresentable`。`ldoc3` 的 1200 本来就在网格上，这一步在设备上是一次空操作，但规则留着：换了 rail 不会因为"这条恰好对齐"而少一条检查。

#### 三种长度：0、1、3

**0 条——聚合没变。** 两种情形：还没人使能过、软件对这条继承来的 rail 本就没有票（不许因为账本是空的就去关它）；或者已落账、且 enable／floor／mode 三段都没变。此时不发 TCS、不触发、不会有完成，票就在**这里**落账——因为不会有一次完成来替它落账。这沿用通道原有的短路，不是本卡新发明的优化。

**1 条——把 rail 留在关的状态。** 一个字：`base+4` 写 0，没有组。在 `ldoc3` 上这条长度**到不了**：唯一能让它变关的是最后一次撤票，而那条被 handoff 规则拒掉；不是最后一次的撤票要么改变了剩下的负载和 mode 字（于是是三条），要么什么都没说（于是是零条）。所以这条长度在 fixture 里用一个 `handoff=0` 的合成 rail 行来证，而不是靠"设备上大概不会出现"。

**3 条——已批的形状。** floor→`base+0`、mode→`base+8`、enable→`base+4`。**顺序就是写序，不是偏移的数字序**，所以这里写死而不是按偏移排序推。mode 只取 4 或 7，判据是聚合负载是否越过 `modeThresholdUA`。

#### 拒绝写在命令之前

五个 `detail`，一条规则一行，全是"先拒后写"，账本不变：

| detail | 条件 | 结果 |
| --- | --- | --- |
| `unbound` | 还没 `init()`，或槽号／地址非法 | `NotReady` |
| `illegal-voltage` | 使能票的 `min>max`，或越出 `info->min..max` | `BadArgument` |
| `aggregate-order` | 折叠后 `min>max`，或负载和越 32 位 | `BadArgument` |
| `last-disable-handoff` | 结果会关掉一条需要手递的 rail，而它已被持票 | `NotPermitted` |
| `floor-unrepresentable` | 8 mV 取整后越过上限 | `BadArgument` |

行上同时印提案（`enable/min/max/load`）、rail 的限（`limit=..`）和结果码——读的人不必去查表就知道是"请求非法"还是"合法请求被已落账的账挡住"，这两种失败的原因不同，不能读起来一样。

`veto()` 在受理那一关就被问一次（`validate()` 里，token 之前），所以在实机上一条非法请求的代价是：一行 `phase=refuse`，零个 token，零次写。

#### 通道仍然守着自己那几条

客户端出字，但**通道仍然是那条 rail 的唯一写者**，所以通道仍要自己查一遍它不能委托的规则：

- 每个字的块内归属：`(address & ~15u) == fAddresses[rail]`，否则 `outside this rail's block`，一个字都不写。
- 条数只能是 1 或 3；其它值一律 `BadArgument`。
- 同一组内低四位不得重复（纵深防御：客户端今天只出 `{0,8,4}`，这条判据现在到不了，留着是因为"客户端可以换"这句话不该由通道假设）。
- 组的容量（`checkGroup`）、空 TCS 的选择、以及"这条 rail 已经有命令在别的 TCS 里"一律 `Busy`，都在 `armFlight` 之前。

通道也不再自己决定用哪一套语义：`begin()` 里 `rail==kRailClientRail` 就换成 `SweetAppsRequestRailProgram`（环上叫 `vrm-rail`），否则仍是 `rail-vote`；`launchRailProgram` 遇到未迁移的 rail 或未绑定的客户端直接 `NotReady`，**不回落到兼容路径**——回落会让环上的 owner 列变成代码并不持有的一句声明。

#### 行形状

新增的行都能与既有行分开读，且都不替代通道自己的 ACK 行：

| 时刻 | 行 |
| --- | --- |
| 绑定 | `SWEET RPMH VRM: rail=ldoc3 address=0x40200 limits=1200..1200 threshold=1 handoff=1; aggregation and encoding owned by the client, other rails unchanged` |
| 派发 | `SWEET APPS QUEUE: phase=dispatch kind=vrm-rail client=0 resource=2 token=3 seq=0 depth=0 wait=direct` |
| 三字票 | `SWEET RPMH VRM: rail=ldoc3 slot=0 vote enable=1 min=1200 max=1200 load=1000 aggregate enable=1 floor=1200 mode=7 count=3 addresses=0x40200,0x40208,0x40204; one TCS, one trigger, write order` |
| 一字释放 | `… vote enable=0 load=0 aggregate enable=0 count=1 address=0x40204 data=0; one command, no group` |
| 零字 | `… slot=0 aggregate unchanged enable=1 floor=1200 mode=7 count=0; no command, no TCS, vote committed here` |
| 成员 | `SWEET RPMH GROUP: token=N kind=vrm-rail member=1/3 slot=0 address=0x40200 data=0x4b0 wait=1; one TCS, one trigger, slot order is write order` |
| 组判词 | `SWEET RPMH GROUP: phase=done token=N kind=vrm-rail count=3 acked=3/3 wait=0x7 enable=0x7; batch complete, members separate` |
| 完成 | `SWEET RPMH: token=N ldoc3 ACTIVE ACK enable=1 mv=1200 mode=7 client=vrm; aggregate committed by the VRM client, physical state unverified` |
| 失败 | `SWEET RPMH: token=N ldoc3 failed rc=… uncertain=1 client=vrm; ledger unchanged, no reset/retry` |
| 保留 | `SWEET APPS QUEUE: phase=detach client=0 cancelled=0 depth=0 detail=rail-program-retained result=0xe` |

组判词那一行是本卡在自检里**改掉**的一处：它原先写死 `kind=rail-vote`，迁移之后就成了一行假话——一条客户端的组会被读成服务自己的票。现在它按 `fRailClientRequest` 印 owner。这条改动不是本卡的设计目标，是本卡**逼出来**的：一个只在"两种所有者共存"时才显形的错误。

#### 判词边界（一次迁移证明什么，不证明什么）

- **证明**：一条 rail 的聚合、编码、落账、拒绝与退出保留，已经由一个独立对象给出，且与兼容路径**逐字同轨迹**（地址、值、写序、mask、状态、聚合、拒绝码）。
- **证明**：其余三条 rail 的语义层没有被顺手改到——它们仍走 `rail-vote`，仍由服务自己记账。
- **不证明**：第二种 VRM 类型（第二条 rail 若形状不同，需要另一张卡）。
- **不证明**：真关一次共享 rail 会怎样。handoff 规则是被**问**到的，不是被实验到的。
- **不证明**：CN0（C4-09）的迁移——ARC 那条链（C4-08）此后已由 0166 单独收口，两张卡的接口刻意互不重叠。

#### 本地检验

- `test-mh2lm-rpmh-vrm-rail.py` 六节：① 同一串九步请求分别经兼容路径与新客户端，比对 `rc`／是否飞行／16 个 TCS 写／状态（除 token）／聚合／持有——**逐字相同**；② 客户端自身的规则矩阵（未绑定、8 mV 网格、两种非法范围、负载溢出、handoff 拒绝、失败退休不落账、`forget` 掉票、非槽号）；③ 通道不肯委托的那几条（块外地址、未迁移的 rail、非法请求不耗 token）；④ 持票保留、非最后撤票同时放票与放槽、复用槽从零开始、detach 行点名新规则；⑤ 行文（绑定行、成员行、ACK 行、其余 rail 仍 `rail-vote`、零字票不印地址）；⑥ 无 ACK 的飞行：不确定、两边账都不动、之后不再写、下一次请求被隔离拒绝且不发 token。
- 同链回归：`test-mh2lm-rpmh-resources.py`、`test-mh2lm-rpmh-clock-vote.py`、`test-mh2lm-rpmh-completion-irq.py`、`test-mh2lm-display-service.py`、`test-mh2lm-rsc-executor-door.py` 全绿。
- 源码门禁写进 fixture 本身：客户端只有一个 `public:`／一个 `private:`、无 `friend`／无 `IOService`、`.cpp` 里没有 `tcsRead`／`tcsWrite`／`mapDeviceMemory`／`setProperty`／任何通道私有字段、`kRailClientRail` 只在头文件里拼一次、`SweetRailHost` 在两个 `.cpp` 里都不出现（迁移靠名字而不是靠散落的常量）。

#### 交付时的预期（0165 打包前）

- 绑定行每次启动一条，且 `rail=ldoc3`。
- 该 rail 的一次自然 1200 mV 票：`kind=vrm-rail` 派发 1 条、成员 3 条、组判词 1 条（`kind=vrm-rail`）、ACK 1 条（`client=vrm`）。
- `ldoa14`／`ldoa17`／`ldoa5`：仍是 `kind=rail-vote`，成员与 ACK 文形不变。
- 干净启动里 `phase=refuse` 为 0；`rail-program-retained` 一般 0（只有消费者持票退出时才有 1）。
- `SWEET RPMH VRM:` 行全部 ≤254 字节。
- 不出现 `count=1`（这条 rail 到不了），也不出现真实关断 `ldoc3` 的证据行。

`ci-0164` 的产物是**迁移之前**的内核，里面还没有 `IOQcomRPMhVRM.*`；fixture 从此指向源码树（`test-mh2lm-rpmh-vrm-rail.py dxb/xnu`）——它编译的就是那两个真文件，比对一个镜像更强。"源树里写了"不等于"内核里有"，这一条由产物自己回答：`ci-0165/kernel.development.mh2lm`（`297189830f1f398d070d486bc3d53ff6158f3ee4e836a57224cb7ea84694c9b9`，18,088,224 B）的 `llvm-nm-19 -n --defined-only` 里有 9 个 `IOQcomRPMhVRM` 符号，连续落在 `0x7b151e4`～`0x7b15b24`：`C1`／`C2` 构造、`init`、`limits`、`veto`、`encode`、`retire`、`forget`、`holds`，一个不少；打包门禁把这 6 个跨翻译单元的成员（`init`／`veto`／`encode`／`retire`／`forget`／`holds`）逐条钉住。

#### 主机侧判词（0165 打包前）

这一卡在主机上收口的是"两个所有者写出的字逐字相同"，而不是"设备上看着像跑通了"。三层证据各管一件事：

- **同一串请求两种走法**：`test-mh2lm-rpmh-vrm-rail.py` 六节全绿（约 4.4 s）。第一节把同一批请求（首发、同值重问、第二位持票人、非最后撤票、最后一次撤票被拒、非法范围、聚合越界）分别交给兼容路径和新客户端，每一跳比 `rc`、是否飞行、16 个 TCS 字（抹掉块的基址后**逐字**比）、状态结构体（除 token）、聚合与持有。**被比的是两个不同的账本对象**（兼容侧 `fAggregate[]`／`fClients[].votes[]`，客户端侧 `fVRM` 的 `fVotes[]`／`fHeld[]`／`fAggregate`），不是同一个东西读两遍——否则证的是"它等于它自己"。
- **客户端自己的规则**：未绑定回 `NotReady` 且一字不出；8 mV 取整；两种非法范围按名拒；已落账的票参与折叠；负载溢出；`last-disable-handoff` 拒；失败退休不动账；`forget()` 掉票；非槽号被拒。每一条都同时断言**账本没变**，而不只是返回码。
- **通道不肯委托的那几条**：块外地址在第一次写之前就被拒、未迁移的 rail 被拒而兼容路径仍是另外三条的主人、非法请求不耗 token。这三条属于 `launchRailProgram`，所以断言写在通道那一侧。

审计器侧：`--c4-07` 人格对合成环与真环都跑过，`selftest-rpmhvrm-auditor.py` **36 个变体全绿**（约 9.5 s）。除"该拒的拒、该收的收"之外，最要紧的是**非冗余**：`limits`／`handoff`／`kindkept`／`addr`／`mode`／`novoterow`／`latevote`／`countzero`／`release` 这九个变体 `--c3-08` 全部接受、`--c4-07` 全部拒——一只"合法组"的环过不了本卡，本卡不是给 C3-08 换个名字。反向锚也在：0164 那只环（迁移之前的那次启动）交 `--c4-07` **被拒**，判词是"the boot that carried the migration has no client row in it"，同一只环交 `--c3-08` 仍然接受——一卡的锚只有它自己那一轮。

打包门禁 `out-bs/mk16k-0165.sh`：404 条字面量、115 个符号。用上一轮内核（`ci-0164`，`b03e2c23…`）干跑，**停在第一个新符号** `__ZN13IOQcomRPMhVRM4initEjPK13SweetRailInfojPKc` 上，在此之前 109 个符号与全部字面量一条不差——门禁确实在核内核，而不是看文件在不在。6 个新符号的 mangle 是在主机 fixture 的 translation unit 上编出来核对的：arm64 的 `uint64_t` 是 `unsigned long long`，所以 `encode` 是 `…6encodeEjyRK…`，不是主机上的 `…6encodeEjmRK…`（同一个坑在 C4-02 的 `requestClockWithdrawalEyj…` 上踩过一次）。再把 0165 形状的字符串表与"0164 内核 + 6 个新符号"的符号表交给全部 25 个门禁块，一次全过——但那次"全过"是拿我自己抄的那份符号表喂的，抄错就跟着一起错。

真内核到货后第一次打包就露了：门禁停在

```
kernel is missing __ZN13IOQcomRPMhVRM4vetoEjRK13SweetRailVotePS0_
```

内核里当然有这个函数，缺的是 mangle 里的那个 `K`——`veto()` 是 const 成员函数，符号是 `__ZNK13IOQcomRPMhVRM4vetoEjRK13SweetRailVotePS0_`。**门禁是对的，抄门禁的人错了**：干跑那一次停在更前面的 `init` 上，这条根本没走到，而合成符号表里的错名与合成字符串表里的错名一致，于是自证了个空。改的是门禁文本，不是内核，也不是判据；`holds()` 一开始就带 `K`，所以这个坑只咬了一处。这条写进脚本注释，理由和 C4-02 那次"少一个 `j`"一样：门禁抓自己抄错，是它应该做的事。

**0165 的产物**（`out-bs/mk16k-0165.sh`，19 张镜像全部 35,545,088 B）：

| 项 | 值 |
| --- | --- |
| 内核 | `297189830f1f398d070d486bc3d53ff6158f3ee4e836a57224cb7ea84694c9b9`，18,088,224 B（CI `SHA256SUMS` 一致） |
| 要启动的那张 | `boot-16k-0165-gpioirq-panel-pipeline-dispcc.img`，`2db16aa1485675aba88eb70a2de6072b8ca06e82d7ebb7f59388f3bd2dac0055` |
| 树 | ADT `8d69b945…`（`-dispcc`：执行器树 + `sweet,rpmhcc`／`sweet,rpmhcc-alias-name`／`sweet,dispcc`／`sweet,clock-diag`），与 0161／0162 落地那两张同族；`unixnu.toml` 只差标题里的轮次 |
| 符号增量 | 9 个新符号（6 个门禁的 + `C1`／`C2`／`limits`），旧符号一个不少；少掉的三个是两个局部跳转表与一个 switch 表的重编号，属代码布局变化 |

顺带修掉一处非本卡、但会咬到每一轮的毛病：打包脚本两次跑同一内核，镜像 sha 不一样。熵只在 FAT 目录项的时间戳上——`mcopy` 默认把落地文件的时间写成**当时钟点**，而镜像头里的 `id` 是 kernel／ramdisk／尺寸的 SHA1，跟着一起动。内容字节两次完全相同（ADT、toml、kernel 逐一比过），变的只有那两三个字节。修法是 `mcopy -m` 加一个固定时间戳（`stamp`），改完连跑两次，19 张镜像 sha 全部相同。这不改变任何判据，但让"你刷的那个文件"与"我产出的那个文件"可以互相对得上——此前每一轮记在文档里的镜像 sha 都只在"那份文件还在"的前提下有意义。

**要刷的那张为什么是 `-dispcc` 而不是 `-clockvote`**：本卡的四个 rail 票不靠任何时钟 opt-in 开关——它们靠 `--rpmh-irq` 带进来的 `sweet,rpmh` 与显示资源节点里的四条 rail 窗口，两种树都有；而 `-clockvote` 那张树的根是 `--clock-provider --gcc --clock-vote-probe --clock-vote`（C2-06 的 GCC 投票），它**不带** `sweet,rpmhcc`／`sweet,dispcc`／`sweet,rsc-*`，所以那张树上的环不可能有 `planID=C4`／`planID=C6`／`SWEET RSC` 的行。`--c4-07` 人格是链式的（`C2-03`→`C4-01`→`C4-06`→`C3-08`→`C4-07`），链首就停在 `C4 owner: expected one exact row, got 0`——那不是本卡被证伪，是这只环里没有 C4 那一段可读。第一次 0165 正是照 `-clockvote` 刷的，环回来了（`003eafca…`），rail 那一半正是预测的形状（见下），但链式判据读不到 C4 段；所以本卡认锚的环换到 `-dispcc` 那张：内核同一个（`29718983…`），只把树换成本轮之前每一次实机都在用的那一张。0161／0162 落地的是同一族（`1211353f…`；C4-04 加上 `sweet,rpmhcc-alias-name` 之后就是 `8d69b945…`），不是为本卡新造的树。

这个岔子值得写下来，因为它是本卡最容易犯的错：**"vote" 这个名字属于 C2-06 的 GCC 票，不属于 VRM rail**。rail 票走的是 C3-08 那条组路，`-clockvote` 的 opt-in 管的是 NPU 的 `vote=` 位；把两件事按名字对上，就会去刷一张恰好缺了要读的那一段的树。

**留在实机上的只有一条**：`ldoc3` 的一次自然 1200 mV 票走 `kind=vrm-rail`（派发 1、成员 3、组判词 1、ACK 1），其余三条 rail 仍 `kind=rail-vote`。这一条在两次启动上都看到了，锚环 `0165-1` 一次跑通整条链，本卡实机收口。

#### 实机结果（0165-0：走错树的那次启动）

环文件 `logs/sweetlog-0165-0.bin`（`003eafca…`，4,198,400 B；头 `ring=4194304`／`total=322678`／`seq=11`，3,974 行，未回卷，第 1 行是 `Darwin Kernel Version …`、末行在 SpringBoard 之后，一次启动的头尾都在）。它是 `-clockvote` 那张树的启动，**不是锚环**：那棵树没有 `sweet,rpmhcc`／`sweet,dispcc`／`sweet,rsc-*`，所以 `planID=C4`／`planID=C6`／`SWEET RSC` 各 0 行，链式人格在 `C4 owner: expected one exact row, got 0` 停住。**它连最前面那道档都过不了**：`--c2-03` 报 `Counter({'snapshot': 11, 'decode': 6, 'map': 5, 'probe': 4, …})`，与钉住的 `map == 4` 不符——`--clock-vote-probe` 让那棵树的 `sweet,clock-provider` 多长出一个子节点，而审计器这四个计数是按 `-dispcc`／`-diag` 那族树钉的。所以 `-clockvote` 从来就不是拉环用的树，这只环是走错门口拿到的产物：它下面引的 rail 行是真话（行是内核打的，同一份内核也在 `-dispcc` 那张里），但它不是可认的环。留着它是因为它先一步把本卡的要件照下来了，也让"选树"这个错误留在记录里。

| 行 | 内容 |
| --- | --- |
| 142 | `SWEET RPMH VRM: rail=ldoc3 address=0x41e00 limits=1200..1200 threshold=1 handoff=1; aggregation and encoding owned by the client, other rails unchanged`——绑定行恰好一条 |
| 2085 → 2094 | `ldoa14`：`kind=rail-vote` 派发 1、成员 `0x42100`\/`0x42108`\/`0x42104` 值 `0x708`\/`0x7`\/`0x1`、`phase=done count=3 acked=3/3 wait=0x7 enable=0x7` |
| 2103 → 2108 | `ldoa17`：`0x41300`\/`0x41308`\/`0x41304` 值 `0xbb8`\/`0x7`\/`0x1`，仍 `kind=rail-vote` |
| 2110 | `phase=dispatch kind=vrm-rail client=0 resource=2 token=3 seq=0 depth=0 wait=direct` |
| 2111 | `SWEET RPMH VRM: rail=ldoc3 slot=0 vote enable=1 min=1200 max=1200 load=21800 aggregate enable=1 floor=1200 mode=7 count=3 addresses=0x41e00,0x41e08,0x41e04` |
| 2112 → 2114 | 三条成员：`0x41e00 data=0x4b0`／`0x41e08 data=0x7`／`0x41e04 data=0x1` |
| 2117 | `phase=done token=3 kind=vrm-rail count=3 acked=3/3 wait=0x7 enable=0x7` |
| 2118 | `token=3 ldoc3 ACTIVE ACK enable=1 mv=1200 mode=7 client=vrm; aggregate committed by the VRM client, physical state unverified` |
| 2119 → 2124 | `ldoa5`：`0x40b00`\/`0x40b08`\/`0x40b04` 值 `0x370`\/`0x7`\/`0x1`，仍 `kind=rail-vote` |

`kind=vrm-rail` 派发 1、成员 3、组判词 1、ACK 1（全环 `vrm-rail` 共 5 行，`client=vrm` 只在 ACK 行出现一次）；`SWEET APPS QUEUE` 的 `kind=rail-vote` 派发 3 条（token 1／2／4）。`phase=refuse` 零条、`WITHDRAW`／`withdraw` 零条、`lastDisable` 零条，组行的 `count=` 只出现 `3`（全环 6 处 `count=1` 都是 `SWEET BATT IRQ` 的 `ies-count=1`），`disable` 的 23 处全在 MDSS 诊断与系统行里——没有关掉任何 shared rail，也没有走 `base+4` 写 0 那条路。

#### 实机结果（0165-1：锚环）

环文件 `logs/sweetlog-0165-1.bin`（`0c58c4d2ad3d45579dff0a1c4f8f7889d180d19308640ae8fb53f22adc75bc56`，4,198,400 B；头 `ring=4194304`／`total=332659`／`flush_sequence=8`，4,029 行，未回卷，第 1 行是内核横幅、末行是 `SWEET AKS: duetexpertd …`）。刷的是 `boot-16k-0165-gpioirq-panel-pipeline-dispcc.img`（`2db16aa1…`，ADT `8d69b945…`）。整条链一次跑通：

```
python3 scratch/artifact-0128/audit-clock-log.py logs/sweetlog-0165-1.bin \
  --c2-03 --allow-baseline-drift --c4-01 --c4-06 --c3-08 --c4-07      # rc=0
```

**迁移没有动时钟票**：`planID=C4` 31 行与 0164 那只环**逐字相同**（31 条字符串全等），`phase` 计数也一样（`encode` 5／`submit` 4／`ack` 5／`attach` 1／`invalidate` 1），`planID=C6` 7 行、`SWEET RSC` 13 行照旧。组门 `limit=4` 也仍在原位：386 行 `phase=selftest ncpt=16 ledger=20 limit=4 one=0 three=0`、387 行 `phase=refuse token=0 kind=selftest-over count=5 limit=4 ncpt=16 ledger=20; refused whole, nothing written, no split`、388 行 `count=5 limit=4 result=0xe00002c7 stored=0 tcs=none; refused, not split`。

四条 rail 在同一次启动里各走一条组（行号取自本环）：

| 行 | 内容 |
| --- | --- |
| 140／142／144／146 | `ldoa14 address=0x42100`／`ldoa17 address=0x41300`／`ldoc3 address=0x41e00`／`ldoa5 address=0x40b00` 四条 `available; inherited rail state unknown` |
| 149 | `SWEET RPMH VRM: rail=ldoc3 address=0x41e00 limits=1200..1200 threshold=1 handoff=1; aggregation and encoding owned by the client, other rails unchanged`——绑定行在四条 `available` 之后才出，恰好一条 |
| 2239 → 2240 | `ldoa14`：`phase=done token=6 kind=rail-vote count=3 acked=3/3 wait=0x7 enable=0x7`，ACK `mv=1800 mode=7` |
| 2246 → 2247 | `ldoa17`：`token=7`，`0x41300`\/`0x41308`\/`0x41304` 值 `0xbb8`\/`0x7`\/`0x1`，ACK `mv=3000 mode=7` |
| 2248 | `phase=dispatch kind=vrm-rail client=0 resource=2 token=8 seq=0 depth=0 wait=direct`——同一条派发路径，owner 是 `vrm-rail` |
| 2249 | `SWEET RPMH VRM: rail=ldoc3 slot=0 vote enable=1 min=1200 max=1200 load=21800 aggregate enable=1 floor=1200 mode=7 count=3 addresses=0x41e00,0x41e08,0x41e04; one TCS, one trigger, write order`——聚合与编码都由客户端给：`load=21800 ≥ threshold=1` 故 `mode=7`，三个字按**写序**落在 `+0`\/`+8`\/`+4` |
| 2250 → 2252 | 三条成员 `token=8 kind=vrm-rail member=1/3 slot=0 address=0x41e00 data=0x4b0`／`member=2/3 slot=1 address=0x41e08 data=0x7`／`member=3/3 slot=2 address=0x41e04 data=0x1` |
| 2253 | `SWEET RPMH IRQ: fresh ACTIVE completion tcs=0 commands=3 entries=0; cleanup pending` |
| 2254 | `phase=done token=8 kind=vrm-rail count=3 acked=3/3 wait=0x7 enable=0x7; batch complete, members separate` |
| 2255 | `token=8 ldoc3 ACTIVE ACK enable=1 mv=1200 mode=7 client=vrm; aggregate committed by the VRM client, physical state unverified` |
| 2261 → 2262 | `ldoa5`：`token=9`，`0x40b00`\/`0x40b08`\/`0x40b04` 值 `0x370`\/`0x7`\/`0x1`，ACK `mv=880 mode=7` |

**和迁移之前那一轮对照，连 token 编号都一样**：0164 第 2267～2273 行是 `resource=2 token=8` 的 `kind=rail-vote` 组（成员 `0x41e00 data=0x4b0`／`0x41e08 data=0x7`／`0x41e04 data=0x1`、`count=3 acked=3/3 wait=0x7 enable=0x7`、ACK `token=8 ldoc3 ACTIVE ACK enable=1 mv=1200 mode=7`），本环第 2248～2255 行是同一组：token 号、地址、值、判词、mV 全部相同，只差 owner 字（`vrm-rail`）、ACK 后缀（`client=vrm`）与多出来的 2249 聚合行。另三条 rail 两环同址同值（`0x708`／`0xbb8`／`0x370`，ACK `mv=1800`／`3000`／`880`）。所以"新旧聚合值和命令轨迹一致"不是靠 fixture 推的，是两次启动逐字对上的。

审计器判词（`vrm_migration`）：`rail=ldoc3 address=0x41e00 limits={min:1200,max:1200} threshold=1 handoff=true bind_line=149 flights_total=1`，唯一一次飞行 `token=8 addresses=[0x41e00,0x41e08,0x41e04] words=[0x4b0,0x7,0x1] vote={min:1200,max:1200,load:21800,floor:1200,mode:7} acked=3/3`，行计数 `rows={bind:1,vote:1,release:0,noop:0,refuse:0,longest:197}`，`other_rails={groups:3,rails:[ldoa14,ldoa17,ldoa5]}`；组判词的归属 `owners={vrm:{rail:ldoc3,groups:1},compat:{groups:3}}`，四次完成事件、`phase=refuse` 唯一一处是 C3-08 的 `selftest-over`（`kind=selftest-over`，与 rail 无关）。

非冗余在真环上也是双向的：0164 与 0165-1 交 `--c2-03 --allow-baseline-drift --c4-01 --c4-06 --c3-08` 都 rc=0，交 `--c4-07` 只有 0165-1 过，0164 是 `C4-07 expected exactly one rail bound to the client, found 0`——`--c4-07` 不是 `--c3-08` 的另一种说法。

#### 失败归属

- **aggregation**：折叠的值、8 mV 取整、负载溢出、`mode` 4／7 的判据、零字短路该不该命中——C4-07。
- **encoding**：三个字的地址／值／写序、一字释放的地址、条数——C4-07；但"字落在别人的块里"这条拒绝是通道的，归 C4-07 的通道门（`launchRailProgram` 的块内检查）。
- **fence**：`lastDisableRequiresHandoff` 的拒绝该不该出现、detach 是否因为持票而被保留——C4-07；真正的供电顺序与共享用户保护仍是 C3-08。
- **TCS 错误**（容量不足、TCS 不空、触发后无 ACK）保留底层 phase：`checkGroup`／`armFlight`／完成判读归 C3-04 与 C2 的事务合同，本卡不改写它们的判词。
- 不迁移的其余三条 rail 的语义仍是原有的兼容层；C4-08／C4-09 各自另算。

### C4-08 迁移现有显示 corner 请求到 ARC 客户端

- **目标**：把现有显示 corner 的资源语义从混合服务分离，保持既有依赖链。
- **前置**：C3-02／04，原 ARC 接口及依赖链可复查；不要求先迁移无关的 VRM rail。
- **需求与边界**：原样保留 CX／MX／MMCX 依赖及未知继承父级 guard；一个显示 corner 请求是本卡唯一接口目标，不增加新 corner、自动 DVFS 或冷上电。
- **本地检验**：原有升降链、受保护父级、部分 ACK／失败账本与旧实现一致；不将 corner 数值当毫伏。
- **实机检验**：一个原有显示 corner 获取／撤回场景命中新客户端，逐级票值和 ACK 次序符合原合同；普通显示路径保持。
- **预期结果**：ARC 语义独立，原有能力与未证边界不变。
- **失败归属**：C4-08 level-map／dependency-order／partial-state；需要新算法则从本卡拆出。

#### 为什么是这条链，以及为什么没有兼容路径

| 段 | 表 | 依赖 | 谁在投 | 本卡搬什么 |
| --- | --- | --- | --- | --- |
| CX | `SweetDisplayCX` | MMCX 的祖先 | MDSS 托管链 | 映射、guard、顺序 |
| MX | `SweetDisplayMX` | MMCX 的祖先 | MDSS 托管链 | 映射、guard、顺序 |
| MMCX | `SweetDisplayMMCX` | 无（被继承者） | MDSS 托管链 | 映射、被继承 |

VRM 卡能"同一句话两种走法"地对账，是因为另外三条 rail 还走兼容层。这一卡没有这个便利：全树只有 **一条** 显示 corner 链，托管显示路径每次启动都投它，没有第二条链可以并排比。所以"迁移前后一致"不能靠在设备上跑两份实现，只能换个方式证：把**迁移前的合同**冻在父 fixture（`test-mh2lm-rpmh-resources.py`）里——它仍旧飞同一串 guard 选择子、同一段升链、同一段降链、同一张 ACK mask——再让新客户端在**隔离**里被逐条钉死，最后让通道那一侧证明它没把不该委托的东西委托出去。

#### 谁持有什么

搬进 `IOQcomRPMhARC` 的：

- 语义 corner → 每段一个原始 DB 下标的 **等级映射**；MMCX 取"比目标低一步"的舍入，MX 不得低于 MMCX 且带 16 的地板，CX 取固定 48 地板，`Off` 全零；选择子是"表里第一个 `>= 需求` 的下标"，越界即失败。
- 每消费者一票的 **账本与最大值折叠**：`veto()` 只折别人的票，自己的提案单独放；准入与派发各问一次，因为请求排队时账本会动。
- **未知继承父级 guard**：只保护 CX 与 MX，把自己抬到表的最后一个下标；**MMCX 从不被 guard**——它是另外两段的推导来源，给它加一个最小值就是在造第二条链。已经在账上的段也不再被重抬。
- **依赖顺序**：抬 `CX → MX → MMCX`，降 `MMCX → MX → CX`。空计划（聚合与已应用相同）在此处就把票落账、不产生任何命令。
- **已应用／已持有账本与部分 ACK mask**：只有成功退休的那一段才动账，`acked` 按段一位；整条链走完才把票写进槽位。

留在通道的（本卡一个字都不碰）：

- DB 行本身、TCS 的选择（计划里每个 rail 都要被这条 TCS 覆盖）、一条命令的形状（address／data／wait／enable／trigger）、fresh completion IRQ、token、以及每段 **100 ms** 的 `fStageDeadline`。超时只 poison 与快照，不回滚、不重试。
- 那条 ACK 行也留在通道：`SWEET RPMH: token=N display ARC ACTIVE ACK corner=… cx=… mx=… mmcx=… mask=…; physical state unverified`。它印的是**等级**，而本卡搬的是**下标**，所以它必须逐字不变——这是本卡唯一能拿"环"直接对账的一行。

#### 行形状

下面每一行取自 `sweetlog-0166-0.bin` 的第 1308、2176–2193 行（`48266dd3…`，`total=331474`／`seq=8`／未回卷，4007 行）：

| 时刻 | 行 |
| --- | --- |
| 绑定 | `SWEET RPMH ARC: supplies=3 cx=0x30000/8 mx=0x30010/8 mmcx=0x30080/7 owner=arc-corner; one chain, no new corner` |
| 派发 | `SWEET APPS QUEUE: phase=dispatch kind=display-corner client=0 resource=0 token=10 seq=0 depth=0 wait=direct` |
| 计划 | `SWEET RPMH ARC: token=10 corner=4->4 stages=5 guards=2 targets=2/6/6 applied=0/0/0; order=guard,raise,lower` |
| 段 | `SWEET RPMH ARC: token=10 stage=1/5 supply=cx selector=7 address=0x30000; one command, no aggregate` |
| 退休 | `SWEET RPMH ARC: stage=1/5 supply=cx selector=7 acked=0x1; this stage only, parents unproven` |
| 完成 | `SWEET RPMH IRQ: fresh ACTIVE completion tcs=0 commands=1 entries=0; cleanup pending` |
| ACK | `SWEET RPMH: token=10 display ARC ACTIVE ACK corner=4 cx=64 mx=384 mmcx=384 mask=0x7; physical state unverified` |
| 拒绝 | `SWEET RPMH ARC: token=N phase=refuse detail=unbound corner=M; no plan, ledger unchanged` |

绑定行每次启动一条，`owner=arc-corner` 是这行唯一的所有者声明；计划行必须先于任何命令，也必须晚于它折的那张表被绑定；第 n 条段行与第 n 条退休行成对，中间恰有一次 fresh completion（五条段行在计划那一刻一次印完，五条退休行则各自等自己那趟回来——2178–2182 之后才是 2183/2185/2187/2189/2191）；`acked` 只增不减，最后一行就是累积。最长的一条 ARC 行 117 字节，离 254 字节的控制台行上限很远。

#### 判词边界（一次迁移证明什么，不证明什么）

- **证明**：这条链的等级映射、折叠、guard、升／降序、已应用账本与部分 ACK mask 由一个独立对象给出，且与冻结的迁移前合同**同轨迹**（选择子、地址、写序、mask、拒绝码）。
- **证明**：通道没有顺手把不该委托的东西交出去——TCS 仍由通道选、一段仍是一条命令、IRQ 仍是 fresh 的、token 与 100 ms 期限仍是通道的。
- **证明到哪为止**：三段的**地址与表长**由绑定行自证（`0x30000/8`、`0x30010/8`、`0x30080/7`，0166 环第 1308 行）；`cx`／`mx` 的**等级值**由早期 `arc cx.lvl`／`arc mx.lvl` 探针 dump 自证（`0 16 64 128 192 256 384 416` 与 `0 16 128 192 256 320 384 416`，NOTES.md:9116–9118），与绑定行报的长度一致；`mmcx` 中间各级从未 dump，只有最后一项（选择子 6 = 384）由 ACK 行自证。合成环现在按这张表重放，十二行 ARC 行与 0166 真环**逐字节相同**——迁移前它是我按"最短升序、能同时复现 `cx=64/mx=384/mmcx=384` 与五次飞行"编的，真环一到就把它改正了。
- **不证明**：等级到物理量的换算。环里印的是 DB 下标与等级，没有任何一行说某个等级等于多少伏——本卡把 corner 当下标用，也不把 corner 数值当毫伏。
- **不证明**：物理状态。一段 ACK 只说明本方命令被触发、自己那一位被读回，这正是 `physical state unverified` 要说的。
- **不证明**：新 corner、自动 DVFS、冷上电——这三件都不在本卡。
- **不证明**：C4-09 的 CN0 配置带宽票；两张卡的接口刻意不重叠。

#### 本地检验

`test-mh2lm-rpmh-arc-corner.py dxb/xnu` 六节全绿（约 4 s），编译的是真文件，不是镜像：

1. **未绑定**拒绝：`NotReady`、不发 token、账本一字不动。
2. **等级映射**：48／16／−1 的算术与"越界即失败"，并断言没有任何一处把 corner 当毫伏；浅表（表比三格短）被拒而不是猜。
3. **折叠与计划**：五段计划 `guards=2 targets=…`、空计划当场落票并印 `stages=0`、三段的降链。
4. **顺序**：抬 `CX→MX→MMCX`、降 `MMCX→MX→CX`、MMCX **不**被 guard。
5. **退休**：只有 ACK 动账、部分失败的账本形状、`describe()` 印的是等级而不是下标。
6. **一次启动走完通道**：TCS 覆盖三段、一段一条命令、100 ms 期限到点只 poison 并出快照、不可映射的 corner 按名拒且不写一个字节。

同一份代码在父 fixture 里仍旧飞迁移前的期望，所以"旧实现被改了"会同时打红两边。变异测试的账：守卫 MMCX、CX 地板 48→64、期限 200 ms、空计划不落票、链没走完先落票、退休不记 mask、通道把每段都当超时——七条全部被抓；唯一漏的一条是删掉 MX 的 `if (required<16) required=16;`，它经 `map()` 到不了（MMCX 的地板已经把 MX 抬在 16 以上），所以按源码文本钉在 fixture 里，而不是假装它能被行为测到。

#### 审计器侧

`--c4-08` 人格对 0165-1 那只真环**被拒**，判词是 "expected exactly one corner client bound to the chain, found 0"——0165 的环里有这条链、没有它的人。同一只环交 `--c4-07` 和 `--c3-08` 仍然接受：一卡的锚只有它自己那一轮。

`selftest-arc-auditor.py` **31 个变体 + 28 只跨人格环全绿**（约 15 s）。除该拒的拒、该收的收，最要紧的仍是**非冗余**：`nobind`／`sameaddr`／`earlybind`／`stages`／`guards`／`guardedmmcx`／`order`／`applied`／`addr`／`outside`／`acked`／`jumped`／`lateplan`／`twoplan`／`stray` 这十五只坏在**本卡新增的行里**，`--c4-07` 与 `--c3-08` 全部接受、`--c4-08` 全部拒——一只"合法组／合法迁移"的环过不了本卡。

真环第一次交上来时先打红的是审计器，不是内核：人格里写着"三址相邻、步长 4"（`addresses == [addresses[0] + 4*r for r in range(3)]`），它来自我给合成环编的那张表，设备印的却是 `0x30000/0x30010/0x30080`。这条断言删掉了，换成两条真能证的：三个地址互不相同（`sameaddr` 变体钉住它）、每条段行印的地址必须等于绑定行给该段注册的地址（`addr` 变体钉住它）。教训写在代码里——**DB 行间距是设备的布局，不是本卡的合同**。

审计器不钉设备等级值：ACK 行印的是等级，人格只拿绑定行印的表长度去判选择子越界，剩下的全部靠**自洽**（计划与账本对得上、段序与地址对得上、mask 只增、ACK 等于累积）。这条边界是刻意的——把 `64/384/384` 写进审计器，就等于把一次观察当成合同。

#### 打包门禁与数字来源

`out-bs/mk16k-0166.sh` 钉 9 个跨翻译单元的 `IOQcomRPMhARC` 符号（`init`／`veto`／`plan`／`entry`／`retire`／`describe`／`supports`／`forget`／`holds`；头内联的 `bound`／`more`／`stage`／`stages`／`acknowledged` 故意不钉，钉了会误拒正确内核），以及 5 条字面量（绑定、计划、段、退休、ACK）。这些行在 `ci-0165` 的内核里数出来是 0（它们还没被写进去），只有 ACK 那一条是 1——**它必须一直是 1，且逐字不变**。符号的 mangle 是从一个小 TU（`clang++ --target=arm64-apple-macos11`，只放这两个类的声明）编出来抄的：arm64 的 `uint64_t` 是 `unsigned long long`（`plan` 是 `…4planEjy…`），`veto` 是 const 成员（`__ZNK…`），第二处出现的同类型走 `S0_` 替换形（`…Ej18SweetDisplayCornerPS0_Pj`）。用上一轮内核（`ci-0165`，`29718983…`）干跑，门禁**停在第一个新符号**
`__ZN13IOQcomRPMhARC4initEPK14SweetArcSupply` 上，在此之前每一道符号门禁与 firmware 钩子检查
都过了——它读的是产物，不是树。第一次真机打包会自己回答这份表对不对：门禁若停在某个符号上，
是表错了，不是内核错了。

0166 内核到货（`bb6fb2cc…`，18,088,904 B，`SHA256SUMS` 一致）后打包一次过：`llvm-nm-19 -n --defined-only` 里
`IOQcomRPMhARC` 符号 13 个，连续落在 `0x7b155fc`～`0x7b161a4`（`C1`／`C2`、`init`、私有 `name`／`map`、
`supports`、`veto`、`plan`、`entry`、`retire`、`describe`、`forget`、`holds`），门禁钉的九个一个不少，
mangle 与抄来的表逐个相符（`plan` 的 `Ejy`、`veto` 的 `S0_`、五个 `__ZNK`）；五条字面量在产物里各数到 1
（包括那条必须逐字不变的 ACK 行）。19 张镜像同尺寸 35,545,088 B，DISPCC 树 ADT 仍是 `8d69b945…`
（与 0161／0162／0165 落地那族逐字节相同），`unixnu.toml` 与 0165 只差标题里的轮次。
要刷的是 `boot-16k-0166-gpioirq-panel-pipeline-dispcc.img`（`80f02ba3…`）。

#### 0166 环上要看到的

- 每次启动 `SWEET RPMH ARC:` 绑定行 1 条，三段的表长度由设备 DB 决定（实测 8/8/7，地址 `0x30000`／`0x30010`／`0x30080`）。
- 那次自有 corner 请求（token 10、`corner=4`、`wait=direct`）：计划 1 条（`stages>0`、`order=guard,raise,lower`）、段行与退休行各 `stages` 条、fresh completion `stages` 条、通道 ACK 1 条，且 ACK 的 `corner`／三段等级／`mask` 与 0165 完全一致。
- 干净启动里 `SWEET RPMH ARC:` 的 `phase=refuse` 为 0（`GROUP` 那条每 boot 一条的自测行不算）；`arc-stage=`（期限快照）为 0。
- 所有 `SWEET RPMH ARC:` 行 ≤254 字节。
- 不出现证据声称"某段电压已到位"或"共享 rail 已关断"。

#### 0166 实机结果：一条链、五段、和迁移前同一行 ACK

`logs/sweetlog-0166-0.bin`（`48266dd3…`，4,198,400 B，头 `total=331474`／`seq=8`／环 4 MiB 未回卷，4007 行、`nul=0`／`replacement=0`）刷的是 `boot-16k-0166-gpioirq-panel-pipeline-dispcc.img`（`80f02ba3…`）。六旗标规范链再加 `--c4-08` 一次过，rc=0：

- 绑定行只 1 条，在第 1308 行——**早于**那次请求（派发在 2176 行），因为它发生在启动装配期，不是请求期。
- 计划 1 条（2177 行）：`stages=5 guards=2 targets=2/6/6 applied=0/0/0; order=guard,raise,lower`。`targets=2/6/6` 是这张表下的映射结果：corner 4 要 384，MMCX 取 6（表长 7 的最后一项）、MX 取 6（384）、CX 取 2（64，固定 48 地板的第一个 `>=`）。
- 段行 2178–2182：`cx/7`、`mx/7`、`mmcx/6`、`mx/6`、`cx/2`——两条 guard 抬到各自表的最后下标（7、7），然后按 `CX→MX→MMCX` 抬、按 `MMCX→MX→CX` 降，MMCX 一次也没被 guard。
- 五趟 fresh completion（2183／2185／2187／2189／2191）与五条退休行（2184／2186／2188／2190／2192）一一交错，`acked` 依次 `0x1`／`0x3`／`0x7`／`0x7`／`0x7`，只增不减。
- ACK（2193 行）：`token=10 display ARC ACTIVE ACK corner=4 cx=64 mx=384 mmcx=384 mask=0x7; physical state unverified`——与 0165-1 那只**迁移前**的环里的那一行**逐字节相同**。
- 干净启动：ARC 拒绝行 0 条（全环唯一一条 `phase=refuse` 是第 387 行 C3-08 自测故意超限的 `kind=selftest-over count=5 limit=4`，每 boot 一条、与本卡无关）、`arc-stage=`（期限快照）0 条、`display ARC failed` 0 条；最长 `SWEET RPMH ARC:` 行 117 B。
- 全环 fresh ACTIVE completion 18 条，0165-1 也是 18 条：迁移**没有多飞一趟，也没有少飞一趟**。

审计器落地判词：`addresses={cx:0x30000, mx:0x30010, mmcx:0x30080}`、`tables={cx:8, mx:8, mmcx:7}`、一条链 `line=2177 token=10 corner=4->4 stages=[cx7, mx7, mmcx6, mx6, cx2] guards=2 acked=0x7 ack_line=2193`。把 0165-1 那只历史环交给 `--c4-08` 仍被判 "expected exactly one corner client bound to the chain, found 0"，反向也成立——**一卡的锚只有它自己那一轮**。

这一轮证到的是：等级映射、折叠、guard、升降序、已应用账本与部分 ACK mask 已经由一个独立对象给出，而通道那一侧一个字节没变（ACK 行逐字节相同、命令数相同、TCS 仍是 `tcs=0`）。没证的是物理状态——ACK 行那半句 `physical state unverified` 原样留着，本卡既没有真关掉过共享 rail，也没有声称做过一次冷上电。

### C4-09 迁移 apps CN0 到配置带宽客户端

- **目标**：把现有 CN0 配置通路票归属 BCM voter 客户端。
- **前置**：C3-02／04／08；原 CN0 样本和应用通道明确。
- **需求与边界**：只迁移 CN0，保留编码、聚合、顺序及 commit／完成语义；数据带宽仍在 display RSC。不将任意 BCM 统一按最大值或任意同值去重。
- **本地检验**：新旧 CN0 命令／聚合轨迹一致，bytes/s 单位及边界、commit 不丢失，发错通道拒绝。
- **实机检验**：原有 CN0 自然请求命中新客户端和 apps IRQ；没有新增 display 数据票。
- **预期结果**：配置带宽客户端独立，但未声称整个 interconnect 框架完成。
- **失败归属**：C4-09 scale／encode／commit／channel-route。

#### 迁移的边界（0168 落地）

这一张卡搬的是**语义**，不是资源集：上一条（C4-08）一次搬三条 supply 的等级链，这一条只搬 apps 侧那一条配置带宽票——它本来就在服务里，是 `kind=register-bandwidth` 那一路，请求里带一个 `bytes/s` 速率，落在 CN0 这个 slave 上，全树只有它一条。

搬走的是三件事，全都只跟数有关：

- **聚**：每个 consumer 一格的票账本，以及"取最大"这条折叠规则。通道不再自己 `max`。
- **编码**：从 `bytes/s` 折到数组收的那个 14 位字段。分母是这个资源自己的几何——DB 行答的 `unit=20000`、`width=4`，加上这条路一直在用的 4 字节总线、1 个端口，分母 80000，商**向上取整**。14 位在这个分母下最多带 `327660000`，超过就**拒绝**，不截断、不夹到上限；速率 0 编成 `0x40000000`，那是"别再整形"的说法。
- **要不要写**：折出来的聚合等于数组已经在被告诉的那个值，就不发命令。这条判断也搬走了，因为它同样是这张账本的函数。

留在通道里的照旧是通道才能负责的：DB 行与走表的 `lookupBCM`、TCS 的选择与冲突筛选、那条命令的写序（先 `Address` 后 `Data`，其余字位置不变）、fresh completion、token、100 ms 期限。客户端不映射寄存器、不发 IRQ、不耗 token、不碰硬件。

一处刻意的形状：请求种类还是 `SweetAppsRequestRegisterBandwidth`，没有新增 kind。这样派发行与 ACK 行一个字节都不用动，迁移的证据就落在"同一行 ACK 前面多了一行落账"上，而不是落在"行变样了"。ACK 那句字面量仍留在通道里。

#### 行形（0168 环上新增的四处）

| 时刻 | 行 |
| --- | --- |
| 绑定（每 boot 一条） | `SWEET RPMH BCM: name=CN0 owner=bcm-cn0 address=0x500a8 unit=20000 bus=4 ports=1; one resource, aggregate and encoding folded here` |
| 要写 | `SWEET RPMH BCM: token=N CN0 encode bytes/s=300000000 aggregate=300000000 y=15000 per-unit=80000 address=0x500a8 data=0x60003a98; one command, one TCS` |
| 不用写 | `SWEET RPMH BCM: token=N CN0 no-write bytes/s=300000000 aggregate=300000000 owned=1 count=0; nothing to tell the array, no TCS` |
| 落账 | `SWEET RPMH BCM: token=N slot=0 commit bytes/s=300000000 aggregate=300000000 owned=1; ledger moved on this ACK only` |
| ACK（**未改**） | `SWEET RPMH: token=N CN0 ACTIVE ACK bytes/s=300000000; apps RSC, not pixel bandwidth` |
| 拒绝：越界地址 | `SWEET RPMH BCM: token=N CN0 refused count=1 address=0x50000 expected=0x500a8; outside this resource, no command` |
| 拒绝：编不出来 | `SWEET RPMH BCM: name=CN0 slot=0 phase=refuse detail=scale bytes/s=… result=0xe00002c2; refused before any command, ledger unchanged` |
| 失败：没客户端 | `SWEET RPMH BCM: client allocation failed; no path for CN0 config bandwidth` |

落账行由 `finish()` 印，**紧贴在 ACK 行上面**——中间不许有别的行。这条位置关系是本卡的一条审计规则：账本只能因为通道自己那条 ACK 而移动，挪到 completion 上、挪到 ACK 之后、或者一条 ACK 配两次落账，都说明它动了别的东西。

#### 判词边界（一次迁移证明什么，不证明什么）

- **证明**：CN0 那一条配置带宽票的折叠、编码、词形、落账、拒绝与退出，已经由一个独立对象给出；带与不带客户端，写进 TCS 的地址与值、命令条数、ACK 行文逐字相同。
- **证明**：账本只在 ACK 上移动。no-write 那次也走同一条 ACK 路径，所以"没有命令"不等于"没有落账"。
- **不证明**：整个 interconnect 框架完成。这一张卡是一条票，不是求解器。
- **不证明**：数组真按 `bytes/s` 整形。ACK 只证明这一侧的命令被触发、自己那一位被读回，行里写的是 `ACTIVE`，不是"跑在某速率上"。
- **不证明**：display 的数据带宽。那条票还在 display RSC 与 MDSS NOC 里，本卡一行都没碰，环上也不许出现新的数据票。
- **不做**：任意 BCM 统一取最大、或把两个资源同值去重。一个客户端只认一行、一个地址、一个聚合。
- **不靠关共享 rail 证明**：不真关、也不声称关过。

#### 本地检验

- `test-mh2lm-rpmh-bcm-cn0.py` 四段：① `clientRules`——客户端自己的规则（未绑定拒绝、8 格之外拒绝、14 位上限恰好可带与恰好越界、0 编 `0x40000000`、`forget` 掉票、`holds`／`aggregate`，且一次拒绝不留下任何状态）；② `channelVote`——一整场票的全程：绑定行先于派发、一条命令 `0x60000f00` 落在这一行的地址、encode／commit／ACK 三行齐全而 ACK 是迁移前那句、状态回读；同一值的第二个消费者得到 no-write 行且 `trace` 为空、不进 `fBusy`（不 `armFlight`）；仍持票的消费者 detach 被留成 `register-vote-retained`；把非聚合槽降到 0 也只是 no-write；把聚合降到 0 才是真命令 `0x40000000`；两个零票之后两次 detach 都只是账本编辑；③ `wrongChannel`——客户端指向另一行、编码给出的地址不属于 CN0，通道拒绝、不发命令、不落账（token 已经发出去，但这一场从没起飞），随后把同一客户端指回 CN0 仍能正常记票；④ `noVote`——没有 CN0 消费者的启动不长绑定行，撤一张从未投过的票仍是它一直是的 NotFound 行。
- 源码门禁写进 fixture：客户端只有一个 `public:`／一个 `private:`、无 `friend`／无 `IOService`、`.cpp` 里没有 `tcsRead`／`tcsWrite`／`mapDeviceMemory`／`setProperty`／任何通道私有字段、`kBusWidth`／`kPorts` 只在类里出现一次、`SweetBCMInfo` 的访问规则按文本断言（它没有显式 `private:`，靠"只有一个 `public:`"锁住）。
- `selftest-bcm-auditor.py` 37 个变体＋75 次跨卡组合，全部落在该落的地方：接受的行必须过，每一个被点名的假话必须被拒，且**只**破坏 BCM 行的假话必须仍被 `--c4-07`／`--c4-08`／`--c3-08` 接受（一卡的锚只有它自己那一轮：0166 那只环有票没有客户端，交 `--c4-09` 必须被判"found 0"；0165 那只 corner 环同样被拒）。
- 同链回归：`test-mh2lm-rpmh-resources.py`、`test-mh2lm-rpmh-clock-vote.py`、`test-mh2lm-rpmh-completion-irq.py`、`test-mh2lm-display-service.py`、`test-mh2lm-rpmh-arc-corner.py` 全绿。

#### 轮号：标着 0167 的那只产物是 0166 的

C4-09 的代码提交（`f096a89`）和文档提交（`8561346`）推上去之后，第一次派发落在 `8a33c25`（`clock-plan: C4-08 主机侧收口（实机待 0166）`）上——那正是 0166 那只内核的构建点：`git diff --stat 8a33c25 001f87d -- dxb tools` 是空的（`001f87d` 是 0166 的打包提交），被编译的源码一模一样，所以产物必然同字节。核对过：`logs/xnu-kernel-0167.gz` 的 `a7e8c7dd…` 与 `xnu-kernel-0166.gz` 逐字节相同，里面 `kernel.development.mh2lm`（18,088,904 B、`bb6fb2cc…`）的 `IOQcomRPMhBCM`／`owner=bcm-cn0`／`loadBCMClient` 全是 0 处；构建树归档里有 `IOQcomRPMhARC.{h,cpp}`、没有 `IOQcomRPMhBCM.{h,cpp}`。这只产物作废，**没有用它出过任何镜像**（`grep -q " $sym\$"` 门禁在符号处当场拒了它）。

同一推送后的下一次派发才编出本轮代码：内核 `36a08e46…`（18,089,696 B，比 0166 多 792 字节），`IOQcomRPMhBCM` 12 处、`owner=bcm-cn0`／`loadBCMClient`／`no-write bytes/s=`／`encode bytes/s=`／`slot=%u commit` 各 1 处，而 `SWEET RPMH: token=%llu CN0 ACTIVE ACK bytes/s=%llu; apps RSC, not pixel bandwidth` 仍是**恰好 1 处**——迁移没有把那条句子变成两句。因此本轮记作 **0168**，镜像为 19 张 `boot-16k-0168-*`（同尺寸 35,545,088 B），拉环用 `boot-16k-0168-gpioirq-panel-pipeline-dispcc.img`（`2d73d251…`，ADT `8d69b945…` 与 0165／0161／0162 那族同源）。

打包时门禁自己抓错一处并改掉：`mk16k-0167.sh` 里 `retire()` 的 mangle 末参写成了 `j`（`unsigned`），而这只是 `IOReturn`、在 arm64 上是 `int` 即 `i`（`__ZN13IOQcomRPMhBCM6retireEjyyyi`）；照旧写法会把一只**正确**的内核拒掉。`mk16k-0168.sh` 已改正，11 个符号逐个在 `llvm-nm-19 -n --defined-only` 上过了一遍。

#### 0168 环上要看到的

- `SWEET RPMH BCM:` 绑定行每 boot 恰好 1 条，`name=CN0`、地址与 `unit`／`width` 取自这一轮 DB 自己答的那条 `metadata ready` 行（0166 环上是 `0x500a8`／`20000`／`4`），不是写死的常量。
- 那次自然请求：`kind=register-bandwidth` 派发 1 条、encode 行 1 条（`y=15000 per-unit=80000`，速率 300000000）、TCS 里 `Address` 与 `Data` 各写 1 次、fresh completion 1 条、落账行 1 条，且落账行**正好在** ACK 行上一行。
- ACK 行与迁移前（0166 环上 `token=11`）逐字节相同：`CN0 ACTIVE ACK bytes/s=300000000; apps RSC, not pixel bandwidth`。
- 第二个同速请求：no-write 行 1 条、`count=0`、没有 TCS 写、没有 completion；它自己那条 ACK 与第一条**逐字节相同**（两个 token 各回一行同样的句子）。
- `SWEET RPMH BCM:` 的 `phase=refuse` 0 条、`refused` 0 条、`client allocation failed` 0 条；所有 `SWEET RPMH BCM:` 行 ≤254 字节。
- 不出现新的 display 数据票：`SWEET MDSS NOC:`／display RSC 的票条数与 0166 相同。
- 不出现证据声称"某资源现在跑在某速率上"或"共享 rail 已关断"。

#### 0168 实机结果：五条新行、同一条 ACK、第二个请求零命令

`logs/sweetlog-0168-0.bin`（`6688b4ea…`，4,198,400 B，`total=349725`／`seq=10`／未回卷，4229 行）跑七旗标规范链再加 `--c4-09`，rc=0：`clock_error=0`、`error_inventory` 空、`clock_warn=4`（`SWEET FB SCANOUT` ×3 与 `SWEET USB` ×2，与 0166 同一份基线漂移）。同一串旗标对 0166 那只环只能走到 `expected exactly one CN0 client bound … found 0`——这正是本卡要的对照：**有票没客户端的那一轮，交本卡的人格必须被拒**。

- 第 1352 行 `SWEET RPMH BCM: name=CN0 metadata ready address=0x500a8 unit=20000 width=4 vcd=5 enable-mask=0`：DB 自己答的那条，与 0166 逐字节相同。
- 第 2312 行绑定行，**每 boot 恰好 1 条**：`owner=bcm-cn0 address=0x500a8 unit=20000 bus=4 ports=1`。地址与 `unit`／`width` 不是常量，是上一条 DB 行给的；这一行是**懒绑定**的产物，所以它紧贴在第一次用到它的派发之前，而不是像 ARC 那样落在装配期。
- 第 2313 行派发行与 0166 **逐字节相同**（`kind=register-bandwidth client=0 resource=0 token=11 seq=0 depth=0 wait=direct`）：请求种类刻意没动，动的是它前面多了三行。
- 第 2314 行 encode：`y=15000 per-unit=80000 address=0x500a8 data=0x60003a98`。分母是这一行自己的几何（`unit=20000 × width=4`），`300000000×4/80000` 向上取整恰好 15000，14 位字段装得下。
- 第 2315 行 fresh completion 1 条，第 2316 行落账 `slot=0 owned=1`，第 2317 行 ACK——**2316+1==2317**：账本只因为通道自己那条 ACK 才移动。第 2317 行与迁移前（0166 环 `token=11` 那行）**逐字节相同**：`CN0 ACTIVE ACK bytes/s=300000000; apps RSC, not pixel bandwidth`。
- 第 2334～2337 行是第二个同速请求：派发 → no-write（`count=0`）→ 落账 → ACK，中间**没有 fresh completion**（2318～2333 全是 MDSS 的行）。第二张票一次都没飞，可它照样落账——"没有命令"不等于"没有账"。
- `SWEET RPMH BCM:` 全环 11 行 = 6 条 DB metadata ＋ 5 条本客户端的行（绑定 1、encode 1、no-write 1、落账 2）；最长一行 157 B；`phase=refuse` 与 `client allocation failed` 各 0 条。全环唯一一条 `phase=refuse` 是 C3-08 的 `SWEET RPMH GROUP` 自测行（第 387 行，0166 同位置同字），不属本客户端。
- 没动别的：`fresh ACTIVE completion` 全环 18 条（0166 也是 18）、`SWEET MDSS NOC:` 1 条（0166 也是 1）、`kind=rail-vote` 15 条、`kind=vrm-rail` 5 条、`refused` 2 条，全与 0166 相同；`clock_phase_counts` 九个相位逐键相同（`submit=4 ack=5 aggregate=6 bind=16 enable=20 encode=5 invalidate=1 disable=2 diag=16`）。
- 与 0166 逐行多重集差分（只比时钟／RPMh／MDSS 判决行）：净多 6 行 = 本卡的 5 行 ＋ 1 条多采到的 MDSS IRQ `stats partial=0`；其余差异都是同形不同数的启动噪声（帧计数 936 vs 932、命令缓冲物理地址、`elapsed-ns`、`tear-line-phase`、`rsc-wrapper-init` 的诊断值）。**没有一条时钟票换了形状。**

这一轮证到哪儿、没证到哪儿，与前面"判词边界"那节一致：ACK 只说明"本方那条命令被触发过、它自己那个位被读回"，`physical state unverified`；数据带宽仍在 display RSC（`SWEET MDSS NOC:` 一条没多），没有对任何共享 rail 做过关断，也没有这样声称。
