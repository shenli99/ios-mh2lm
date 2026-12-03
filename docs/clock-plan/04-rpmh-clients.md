# C4：RPMhCC 与其他资源客户端

[返回总计划](../CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md)。各卡默认遵守[总计划 3.5 共享约束](../CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md#35-所有卡共享的默认约束)，卡内只写特有边界。状态：C4-01 已实机收口（0158 默认档四行全中，见下）；C4-02 已实机收口（0159 九段全链同一条 token，见下）；C4-03 已实机收口（0161 环 rc=0：三飞全链，登记/句柄/diag 三处 `caps=0x302` 一致；0160 那一处登记行自漂已并成同一个常量，见下）。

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
