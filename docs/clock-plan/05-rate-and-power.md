# C5：频率控制、本地电源域与 corner 协调

[返回总计划](../CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md)。各卡默认遵守[总计划 3.5 共享约束](../CLOCK-SYSTEM-IMPLEMENTATION-PLAN.md#35-所有卡共享的默认约束)，卡内只写特有边界。状态：**C5-01 已收口（本地电源域的只读资源接口，0169 实机，环上六行、零写入）**；**C5-02 落地完成、实机受阻（缺冷态样本：这个 boot 第一次看该域就已经是 on，只能观察到继承态，按本卡自己的判据不能算通过）**；**C5-03 已收口（0171 实机：塌缩被一行带名字的拒绝挡住，结论是"本板上没有合法窗口"）**；**C5-04 已收口（0172 实机：19.2 MHz↔9.6 MHz 往返一次、四笔 store、复原后 CFG 与到达值逐字节相同；这一卡证的是编码，不是频率）**；**C5-05 已收口（0173 实机：四行扫描按词表序把三个名字拒得有名字、一个源答成"已在位"，前向与复原都带 `parent=xo sel=0->0`，`writes=4 parents=4 parent-refusals=3`／`evidence=proven`；真环同时打红了审计器一处——它把成功探针行的 `div` 当成单个数字，而产物印的是一对，合成环当时照着审计器写，两边一起错。这一卡证的是父源解析与掩码所有权，不是一次 mux 移动，也不是频率）**；**C5-06 已收口（0174 实机：分数请求落在正向 store 之前、一行 `mnd-width-zero` 237 B 与交环前写下的逐字相同，账行 251 B 成为全环最长、离 254 只剩 3 B，`fractional=1 fractional-refusals=1` 而其余计数与 0173 逐字相同；本树上没有一个带分母的 RCG：每一个 RCG 的 `mnd_width` 都是 0，vendor 的频率表只有 19.2／9.6 MHz 两行，所以这一卡收在"分数请求被拒的理由是准的"上，M/N/D 一个字都没有写）**；**C5-07 已收口（0175 实机采样到达六字与 `users-present` 拒绝；0198 实机四轮补齐从已配置 STANDBY `0x800004` 3-store 启动锁相 600 MHz `0xd0800005`、`polls=2` 真机证据）**；**C5-08 已收口（0198 实机：`disp_cc_pll1` `caps=0x301`，息屏先切 `AHB RCG` 至 `XO 19.2 MHz` 并核查 4 候选 RCG 零选中 `PLL1`，连续 4 轮 3-store 干净停入 STANDBY `0xd0800005->0x800004`、`op=0x1->0`、`usr=0x7->0`、`polls=1`、`direct-writes=0` 并均成功重启复原，`--c5-08` 审计 `rc=0` / `evidence=proven`）**；**C5-10 已收口（0176 实机：`cc1:0x5` 上两诊断消费者 `arb-a`/`arb-b` 完整走完 10 步——合法区间→`range-conflict`/`exact-conflict`/`shared-parent-denied` 三种零读零写拒绝且保持旧票与硬件配置不变→兼容重叠 `active=2`→撤回冲突方→真实降频 9.6 MHz 两写→撤回→真实复原 19.2 MHz 两写→`active=0`，`arb-done detail=arb-verified stores=4 polls=2 writes=8`、`evidence=proven`）**；**C5-11 已收口（0178 实机：`cc1:0x5` 预置 9.6 MHz 后经 `IOQcomRPMhCornerBridge`＋真实 `SweetRPMh`/`IOQcomRPMhARC` 完成 5 阶段 `token=6 corner=1->1 cx=64 mx=128 mmcx=64 mask=0x7` 与 `scale-power-ack level=64`，随后才落升频两写 `write=11/12` 回到 19.2 MHz，`scale-done detail=scale-verified stores=4 polls=2 power-held=1 writes=12`、`evidence=proven`；0177 实机同步抓出并修复 `SweetMDSSClock.inc` 共享 ARC 准入门误查本次增量 `power.acknowledged==7u` 而非聚合确认 `power.known==7u` 的潜伏缺陷）**；**C5-12 已收口（0179 实机：独立共享同侪 `client=3` 持有 `LOW_SVS` 底线后，`scale-down` 先落降频两写 `write=13/14` 将 `cc1:0x5` 降至 9.6 MHz 并输出 `scale-down-clock`，随后才通过真实 `SweetRPMh`/`IOQcomRPMhARC` 退回本方 `client=2` 投票 `token=8 corner=0->1 stages=0`，`scale-down-power-ack` 分开记账 `own=min-svs agg=low-svs level=64 retained=1`，随后复原 `19.2 MHz` `write=15/16`，`scale-down-done detail=down-verified stores=4 polls=2 writes=16`、`evidence=proven`）**；C5-09 待按需开展（当前无多路 PLL 分支独立停启需求）。

## 阶段目标与退出条件

各硬件类型先做一个已证样本；本地电源域与远端供电票分别验收。divider／RCG／PLL 可以在已确认且被保留的足够供电下单独验证；不能以电源占位成功作为前置。主动变频需要实际拥有的时钟、可停止消费者及适当的完成证据。

### C5-01 发布一个本地电源域的只读资源接口

- **目标**：通过公共电源域句柄描述并查询一个本地 GDSC。
- **前置**：C1-04；所属 CC 已初始化；补齐该域样本卡及域外访问通路。
- **需求与边界**：域操作仍调用唯一 CC 寄存器 owner；只发布归属、父依赖、支持能力和可合法读取的状态。域关闭时禁止为了查询访问域内寄存器，不建立第二个 MMIO writer。
- **本地检验**：缺访问时钟／供电时返回不可读；多域归属与 inherited 状态；未知供电不标 On。
- **实机检验**：在有效访问凭据下取得指定域的状态／来源；不可访问条件通过无写诊断拒绝。
- **预期结果**：电源层能引用该域，尚无 power-on/off 能力。
- **失败归属**：C5-01 ownership／access／state-decode。

#### 只读的边界（0169 落地）

provider 交出的第二个句柄是 `IOQcomClockDomainHandle`（`IOQcomClock.h`）：`copyInfo`／`copyState` 答归属与状态，`powerOn`／`powerOff` 一律 `kIOReturnUnsupported`（`0xe00002c7`）——上电属于 C5-02，掉电属于 C5-03，这一卡连一个可写的入口都不留。身份是 `(controller, localID)` 这一对，不是名字：`cc1:0x1` 在时钟表里是一个真实的访问时钟、在域表里根本不存在，同一对在不同表里是两个东西，所以**类型也是身份的一部分**。没有加 `sweet,power-domains` 这类新 ABI——现在没有消费者要按属性取域，加了就是给未来留一个没有证据的空壳。

读一次域状态要过四道门，四道都在任何 owner 读之前；任何一道不过就带着 `reads=0` 返回，调用者的结构体保持 `memset` 之后的样子：

- **能力位**：没有 `kIOQcomDomainCapQueryState` 就 `detail=capability-absent`。
- **供电声明**：只有 `kIOQcomDomainCX` 的域才谈状态，其余（含 `unknown`）`detail=supply-absent`——未知供电不标 On，连"读一下试试"都不做。
- **访问时钟**：provider 在自己的时钟表里找那一对（`access=cc1:0x1`），**当场**向它的 owner 要一次状态，要求这一次回答是 `enable=1`，并把那个字（`access-raw`）随行交出。这一道是**实时**的，不是从绑定那一刻的答案里取的：绑定只记下身份与那一代（`reads=0`），因为"上一次问它时它还开着的"是一个关于已经过去的时刻的判断。代价是每次查询多一行 GCC 自己的解码行（第 439 行），它落在绑定与查询之间、是这一卡让环多出来的唯一一行。这句话是照 0169 的环改的：代码从一开始就是实时重读（夹具按 `AccessController::copyClockState` 的调用次数钉住），但本卡首版文档写成"用这个 boot 已经答过的字当凭据"，而环上摆着第三次解码——文档与代码不符时，改的是文档。
- **owner 读**：最后一次，交给唯一 owner 的 `copyDomainState`，它只发一次有界 load（`0x3000`，落在这个后端已经映射的窗口里）——读的边界就在这一处。

域关着不等于允许去碰域内寄存器：读的是 GDSCR 自己，那个字 SweetMDSS 在域塌缩时也照读；被这一卡排除在外的是 MDSS／DSI／RSC／PHY 那些域内窗口，一个都没有再开。全卡没有第二个 MMIO writer——`writes=0` 既在收尾行上，也在夹具的全局写计数上。

`verdict` 只由 provider 定，owner 只给事实（原始字、`device-on`、`owned`）：读失败 `unreadable`；供电不是 CX `unknown`；`hw-control` 或 `override` 立着 `unknown`；剩下的才交给 owner 自己的 on-test（`kIOQcomGdscOnMask=0x80000007`）。于是 `pwr=1 col=1`（bit31 立着、`SW_COLLAPSE` 还压着）是 `off`——不是 `on`，也不是 `unknown`；三栏分开印正是为了让这一档读得出来。`inherited=1` 是"第一次看它就已经是 on"，和"这次开机把它打开的"是两件事，C5-02 的通过条件（"若只能观察继承 On，不能判此卡通过"）就建在这条区分上。`owned=0` 是 owner 自己说的"我不认这个域"，provider 据此不给任何切换授权。

#### 行形（0169 环上的六处）

数值以这一轮自己的环为准：`raw`／`verdict`／`enable` 是设备答的字，不是常量——审计器从 `raw` 重算每一栏，`0x3000` 那个字是 0168 和任何合成环都推不出来的唯一一格。六处里五处是这一卡自己的行形，第六处是那道门的实时重读：它走 GCC 原有的 `planID=C2` 解码行，没有新行形，却是这一卡让环多出来的一行。

| 时刻 | 行 |
| --- | --- |
| 发布（`publishDomains`，每 boot 一条） | `SWEET CLOCK: planID=C5 resource=cc2:0x3 owner=dispcc phase=domain-publish result=0 gdscr=0x3000 caps=0x1 supply=0x1 access=cc1:0x1 owned=0 writes=0` |
| 绑定 | `SWEET CLOCK: planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-bind result=0 generation=1 gdscr=0x3000 access=cc1:0x1 supply=cx caps=0x1 owned=0 reads=0` |
| 门（每次查询一次，走 C2 行） | `SWEET CLOCK: planID=C2 resource=cc1:0x1 phase=decode result=0 detail=parent-rate-unknown enable=1 off=1 raw=0x80000003 known=0` |
| 查询（整轮一次） | `SWEET CLOCK: planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-query result=0 verdict=on pwr=1 dev=1 hwctl=0 ovr=0 col=0 inh=1 owned=0 supply=cx access=cc1:0x1 enable=1 access-raw=0x80000003 raw=0xf822f000 reads=6` |
| 刻意拒绝 | `[WARN] SWEET CLOCK: planID=C5 resource=cc1:0x1 consumer=sweetclock-diag phase=domain-bind result=-536870160 detail=domain-not-published reads=0` |
| 收尾 | `SWEET CLOCK: planID=C5 consumer=sweetclock-diag phase=domain-done result=0 detail=read-only-reference domains=1 queries=1 refusals=1 writes=0` |

`generation=1` 是那一格自己的注册纪元，不是常量：同一棵树上 0168 报 2、0169 报 1，读的人拿它去对那一格的注册行，所以审计器比的是那两行，不是这个数。`raw=0xf822f000` 与合成环的 `0x80000000` 不同而判决相同：bit31 立着、bit0~2 全清，`(raw & 0x80000007) == 0x80000000` 成立，高位是显示时钟树的状态、不是这个域的状态。`reads=6` 也不是"这一趟读了六个字"：那是 owner 窗口的累计计数（面板那条流水线在本趟之前已经读过），本趟只多读一个字，行上文只印出三个字——所以审计器**不再**断言 `reads == 印出的字数 + 1`，它断言的是"本趟之后计数不少于此前印出的字数"，外加一条独立的"全环没有别的通路读过 `0x3000`"。

拒绝那一行的 `-536870160` 就是 `kIOReturnNotFound`（`0xe00002f0`）：`cc1:0x1` 是同一对身份在两套表里的两次回答，时钟表里有、域表里没有——它不是"没找到控制器"，是"这张表没有这个格"。这一行紧跟在查询之后，因为诊断先把有域的控制器问完，才去探那个一个域都不发布的控制器。

#### 落地时证据（0169 之前）

- **代码**：`IOQcomClock.{h,cpp}` ＋109／+341 行、`IOQcomDispCC.{h,cpp}` ＋49／+117 行，全部落在既有的两个 owner 里，没有新文件、没有新 MMIO 窗口。
- **主机夹具** `tools/tests/test-mh2lm-clock-domain.py`（623 行，四段）：契约自己的零默认（一个域都不发布的后端照 `kIOQcomDomainMax` 上限答 0 条）／四道门的顺序与判决矩阵（on、off、未知供电、硬件控制、override、塌缩待决、未知 localID、越界 ID、owner 答到别的格、撤注册后 generation 作废、继承锁存、不支持的上电对）／诊断列表那条 opt-in 通路（含"一条都没有"的形状）／真实 DISPCC 的那个域（一次一个字、经它自己的有界 helper）。`writes()==0` 在每一段末尾。三个变异都当场打红并已复原：把**访问时钟那道门**打开（`access-absent` 那条就变得可读）→ `test.cpp:3923` 的 `copyState` 断言；把**供电那道门**打开（未知供电照读）→ `test.cpp:3911` 同一条断言；把 **on-test 换成单看 bit31** → 夹具正文那条"这个判据只许出现一次"的文本断言（`test-mh2lm-clock-domain.py:70`），它连"判据被换掉"都不许，更不用说换成一个更松的判据。
- **审计器** `scratch/artifact-0128/audit-clock-log.py` 的 `--c5-01`：六条正则（发布、绑定成、绑定拒、查询成、查询拒、收尾）＋ `check_clock_domain`，判决写进 `verdict['clock_domain']`，判词另存 `-c5-01.json`；绑定行的 `generation` 必须等于那一格自己的注册行，查询行与发布行必须是同一对身份、同一个 `gdscr`；`writes` 必须为 0，`domains`／`queries`／`refusals` 必须与行数相等；绑定与查询之间**必须恰好有一行** `planID=C2 resource=cc1:0x1 phase=decode`（门是实时重读），并且这一 boot 里对该时钟的每一次解码都得出同一个 `(enable, raw)`——同一棵时钟树在同一个 boot 里没有两个值。它**蕴含** `--c6-01`（没有 DISPCC 就没有这个域），并要求环里允许出现恰好一条 C5 WARN（拒绝那一行），其余 WARN 照旧算漂移。
- **合成环** `scratch/artifact-0128/make-c5-01-ring.py`：41 个只坏一处的变体＋两个接受态（域开／域关）＝43 只环，全部由 0168 那只真环的原文改出来，`raw` 的两档是 `0x80000000`／`0x0`。门那一行不是编的：它把 0168 环上 `cc1:0x1` 自己那条解码行**逐字**取出来当门行（门问的是同一个寄存器，字必须一样），所以 `gateword` 那只变体只要把 `raw` 改成 `0x80000005` 就同时破了"同一个字"和"enable 一致"两条。
- **自检** `scratch/artifact-0128/selftest-c5-auditor.py`（约 12 s）：43 变体 × 3 人格全绿，且**非冗余**——本卡人格拒 0168（"0 power domain(s)"），而 `--c4-09`／`--c6-02` 仍收 0168、并且**拒**这一轮的环（域行不是它们该预言的），一条 ERROR 行同时打红三者。门的两条拒绝是后加的：`nogate` 删掉绑定与查询之间那一行（"凭据是绑定那一刻记下的"），`gateword` 让它读出一个不同的字。
- **打包门** `out-bs/mk16k-0169.sh`：7 个符号（三个基类默认答法＋显示后端的发布与三个覆写）＋5 条字面量。这一卡没有任何函数按名字跨翻译单元调用——provider 只经 vtable 进入后端——所以门钉的是签名（改名就红）与行（不印就红），而 vtable 符号 `__ZTV12IOQcomDispCC` 早于这一卡，钉它等于没钉。0169 内核到手后逐条重数：五条字面量在 `kernel.development.mh2lm` 上各 1 次，七个符号在 `nm.txt` 上各 1 条；同一次重数把整张脚本的 142 个门禁符号全查了一遍，零缺失。门里没有门那一行的字面量——门走的是 GCC 已有的解码行，没有新字符串，这也是它当初没被记账的原因（见下）。
- **一处返工**：查询行首版 267 字节，超过控制台每行 254 字节的上限，会被行缓冲截断（这是 C3-06 `step=2` 那一行教过的同一个坑）。六个派生标志改用字段名的前三个字母（`pwr`／`dev`／`hwctl`／`ovr`／`col`／`inh`），最长形态 245 字节；审计器正则、合成环、夹具断言与源码注释同步改，缺陷没有单独成为一次提交，而是被折进本卡那一次提交里。

#### 0169 实机证据

- **产物**：内核 `/tmp/k0169/kernel.development.mh2lm`（18,092,816 B，`d3f8b0eb…`）打进 `out-bs/boot-16k-0169-gpioirq-panel-pipeline-dispcc.img`（35,545,088 B，`b76cf1f6…`，与 0165／0166／0168 同族同尺寸）；该镜像经 `fastboot boot` 起飞一次，交回 `logs/sweetlog-0169-0.bin`（4,198,400 B，`a485452c…`，`total=334919`、`flush_sequence=8`、未回卷、`nul=0`、4031 行）。
- **一次 rc=0**：八个旗标的规范链 `--c2-03 --allow-baseline-drift --c4-01 --c4-06 --c3-08 --c4-07 --c4-08 --c4-09 --c5-01` 全绿，判决写进 `device-log-review-c5-01-c4-09.json`。
- **六行**：发布第 161 行、绑定第 438 行、门第 439 行、查询第 440 行、拒绝第 441 行（`[WARN]`）、收尾第 442 行；最长一行 235 字节（上限 254）。发布行在这一 boot 的时钟登记之后、六行里的第一行，说明域是随 DISPCC 的登记一起交出去的；绑定、门、查询、拒绝、收尾五行紧挨着，是诊断那一段。
- **判决**：`cc2:0x3 on at 0x3000`，`raw=0xf822f000`、`reads=6`、`generation=1`；拒绝 `cc1:0x1` → `-536870160`／`domain-not-published`／`reads=0`；`domains=1 queries=1 refusals=1 writes=0`，而全树 `clock_error=0`、`error_inventory` 空。`clock_warn=5` 全是允许的：四条是 C6-01 列表那四台"注册了但没打开"的时钟，第五条就是这一卡的主动拒绝。
- **按真环改的判据**：`raw` 的常量钉（原写 `0x80000000`）删掉，改成从 `raw` 重算六栏＋"判决 on ⇒ 设备自己的 on-test 成立"；`reads == 印出的字数 + 1` 改成 `reads >= 印出的字数 + 1` 并另钉"全环没有别的通路读过 `0x3000`"（`grep offset=0x3000` 零行）；`generation` 一直是比对那两行、不是钉数。
- **形状账目的一处返工（本卡真正打红审计器的地方）**：整链第一次跑，默认形状检查报 `decode=7` 而它按已记账的卡只认 6 —— 多出来的正是第 439 行，门在查询前对访问时钟的实时重读。处理方式不是把 6 改成 7：`check_clock_domain` 现在必须**证明**绑定与查询之间恰好有一行该时钟的解码行（`nogate`／`gateword` 两只变体钉住这条证明），再把这 1 行记在 `C5-01` 名下从共有相位里减掉；`check_gcc_shape` 那边则要求它是整个 boot 的**最后**一条解码行，且与该时钟此前每一次解码同值。合成环同步长出这一行，环数从 41 变 43。
- **这一卡的写入面**：`writes=0` 在收尾行与诊断终行上同时为 0，全环没有一条 `phase=...write...` 的 C5 行；域内窗口（MDSS／DSI／RSC／PHY）在这一轮仍是一个都没开。

### C5-02 打开一个获准的本地 GDSC

- **目标**：按已核实流程把一个由驱动接管、原本关闭的域变为可用。
- **前置**：C5-01；真实供电／corner、域外访问时钟及必需 reset／隔离条件已由已验接口建立。
- **需求与边界**：只一种 GDSC 变体、一个域；保留 HW_CONTROL／override 等边界。不改该域 PLL／RCG，不实现自动掉电。
- **本地检验**：已知时序、PWR_ON 等该类型完成条件、超时及部分上电保留；依赖不全不得写。
- **实机检验**：从明确关闭状态执行 on，记录实际控制写和域就绪，再执行允许的只读访问。若只能观察继承 On，不能判此卡通过。
- **预期结果**：该域主动上电可用；供电电压物理值仍另列证据。
- **失败归属**：C5-02 dependency／control／power-on-wait；缺冷态样本则受阻。

#### 开关的边界（0170 落地）

上电走的是和查询同一条路：`IOQcomClockDomainHandle::powerOn` → provider 的 `setDomainPowerInternal` → 唯一 CC owner 的 `powerDomainOn`，consumer 记作 `handle`。句柄不绕过 provider 直接找 owner——那会是第二条准入通路，带一套自己对"依赖是否满足"的理解。`powerOff` 仍然是 `kIOReturnUnsupported`：掉电是 C5-03，这一卡不开反向口子。`IOQcomDomainPower` 是 owner 对"刚才发生了什么"的完整交代（起始字、控制字、轮询数、写了几次、超时与否），失败时也交。

**依赖不全不得写**在这里是代码属性，不是调用者的自觉：六道门全部在 owner 被调用之前，任何一道不过就 `memset` 之后原样返回，窗口一个字都没动。

| 门 | 判据 | 拒绝时 |
| --- | --- | --- |
| 注册纪元 | `retainController` 还认这一代 | `detail=controller-absent` → `kIOReturnNotReady` |
| 发布 | owner 的 `copyDomainInfo` 答的就是这一对 `(controller, localID)` | `detail=domain-not-published` → `kIOReturnNotFound` |
| 能力位 | `kIOQcomDomainCapPowerOn` 立着 | `detail=capability-absent caps=%#x` → `kIOReturnUnsupported` |
| 供电 | 声明了（`domain!=0`）且是本树认得的 `kIOQcomDomainCX` | `detail=supply-absent`／`detail=supply-unknown supply=%#x` |
| 归属 | owner 自己认这个域（`owned`） | `detail=not-owned` → `kIOReturnUnsupported` |
| 访问时钟 | **当场**向那个时钟自己的 owner 要一次状态，要 `enable=1` | `detail=access-absent access=cc%u:0x%x enable=0` |

owner 之内还有三道自己的判据，同样在写之前：读不出那个字就 `read-refused`（`kIOReturnNotReady`）；`HW_CONTROL` 立着是 `hardware-control`、`SW_OVERRIDE` 立着是 `software-override`（都是 `kIOReturnUnsupported`）——这两种情况下这个域的开关不由软件说了算，写进去只是让人误会。

真正的写只有一次，值就是 `before & ~SW_COLLAPSE`：只清塌缩位，别的位（保留位、别人正在用的位）原样带回去。写完后的等待走这个块自己的完成条件——不是缓存位、不是固定的"睡一会儿就假定好了"：**新 load** 一次一次读那个字，on-test 是 `(raw & 0x80000007) == 0x80000000`，最多 32 次、间隔 1 ms，第一次立刻读（已经起来的 GDSC 不该白付一次睡眠），所以预算是读者能算出来的一段时长。超时就带着那一次写留在那儿，`detail=no-completion`、`timedOut=1`、`kIOReturnNotReady`——**不回滚**：部分上电是被保留的事实，不是要抹掉的痕迹，抹掉会让下一个读这个域的人看不到发生过什么。

**已经 on 的域一个字节都不写。** 这是这一卡最要紧的一条：写一个它已经持有的字，会把"这一次开机继承了某个状态"变成"这一次开机自称作过一次切换"。所以那一档是 `detail=already-on`、`stores=0`、`transitioned=0`、`completed=1`、`kIOReturnSuccess`——成功，但不是证据。`powerDomainOn` 也不碰 `fGdscInherited`（那个锁存在第一次 `copyDomainState`）：`inh=1` 说的是"这次开机第一次看它时它就是开的"，与这一趟做了什么无关，两件事分开记才读得出 0169 的 `inh=1` 和 0170 的 `transitioned=0` 是同一个事实的两次陈述。

`reads` 沿用 owner 窗口的**累计**读计数（面板流水线在本趟之前已经读过），不是"这一趟读了几个字"：查询行 0169 是 6、0170 是 7，差的那一个是上电自己的第一次 load。审计器因此比的是"上电的 `reads` 小于查询的 `reads`"，再单独钉"全环没有别的通路读过 `0x3000`"。

#### 行形（0170 环上的八处）

上电必须落在两处实时重读之间：绑定给它身份与纪元，紧接着的那次解码是它进门前对访问时钟的现场确认，它答完之后紧跟第二次解码——那是查询自己的现场确认。两行解码必须同值（同一棵时钟树在同一个 boot 里没有两个值），这一个"夹住"就是"拿的是这一次的回答"的证明，也是审计器不接受"把上一次的旧答案当凭据"的方式。

| 时刻 | 行 |
| --- | --- |
| 发布（`publishDomains`，每 boot 一条） | `SWEET CLOCK: planID=C5 resource=cc2:0x3 owner=dispcc phase=domain-publish result=0 gdscr=0x3000 caps=0x101 supply=0x1 access=cc1:0x1 owned=1 writes=0` |
| 绑定 | `SWEET CLOCK: planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-bind result=0 generation=1 gdscr=0x3000 access=cc1:0x1 supply=cx caps=0x101 owned=1 reads=0` |
| 门（进门前的现场确认，走 C2 行） | `SWEET CLOCK: planID=C2 resource=cc1:0x1 phase=decode result=0 detail=parent-rate-unknown enable=1 off=1 raw=0x80000003 known=0` |
| 上电（整轮一次） | `SWEET CLOCK: planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-power result=0 detail=already-on before=0xf822f000 after=0xf822f000 control=0 stores=0 polls=0 reads=6 transitioned=0 completed=1` |
| 门（查询前的现场确认，走 C2 行） | `SWEET CLOCK: planID=C2 resource=cc1:0x1 phase=decode result=0 detail=parent-rate-unknown enable=1 off=1 raw=0x80000003 known=0` |
| 查询 | `SWEET CLOCK: planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-query result=0 verdict=on pwr=1 dev=1 hwctl=0 ovr=0 col=0 inh=1 owned=1 supply=cx access=cc1:0x1 enable=1 access-raw=0x80000003 raw=0xf822f000 reads=7` |
| 刻意拒绝 | `[WARN] SWEET CLOCK: planID=C5 resource=cc1:0x1 consumer=sweetclock-diag phase=domain-bind result=-536870160 detail=domain-not-published reads=0` |
| 收尾 | `SWEET CLOCK: planID=C5 consumer=sweetclock-diag phase=domain-done result=0 detail=inherited-on domains=1 queries=1 refusals=1 writes=0 attempts=1 powered=1 transitions=0` |

两处数字是从 0169 的环上**换掉**的，不是设备变了：发布行的 `caps` 由 `0x1` 变 `0x101`（这一卡声明自己能上电）、`owned` 由 `0` 变 `1`（这一卡接管该域）——`caps`／`owned` 都是 owner 自己那张表里的字段（`dispDomains[0]` 末尾的 `true`），设备那边一个字节没动。审计器把这件事也钉死了：同一个发布行在 `--c5-01` 人格下必须 `owned=0`、在 `--c5-02` 人格下必须 `owned=1`（`audit-clock-log.py:7014`），所以两种读法不能互相兼容，也不能靠在环上放宽来凑。

上面这一栏是 0170 的环**逐字**印出来的（见下一节），不是事先排的字：`raw`／`access-raw`／`reads` 是设备答的，`caps`／`owned` 是驱动自己声明的（见上）。三处随这一卡换形：发布行的 `writes` 从常量 0 改成 owner 自己的写计数（`%llu`）；收尾行长出 `attempts`／`powered`／`transitions` 三个计数（`writes` 是这一趟写了几次，`powered` 是上电成功几次，`transitions` 是其中真的发生了切换几次——三个数分开才让"成功但没切换"读得出来）；收尾的 `detail` 只有 `transitions` 非零才是 `powered`，其余是 `inherited-on`。

#### 落地证据（0170 之前）

- **代码**：`IOQcomClock.{h,cpp}` ＋45／＋151 行、`IOQcomDispCC.{h,cpp}` ＋36／＋127 行（删 1／8／9／7），全部落在既有的两个 owner 里，没有新文件、没有新 MMIO 窗口；`IOQcomDispCC` 新增的唯一写入口 `writeRegister` 拒绝坏基址、未对齐与越界（各自 `fWriteFailures++`），成功才 `dmb oshst` 再落盘，写计数只在它里面动。
- **主机夹具** `tools/tests/test-mh2lm-clock-domain.py`（939 行，＋347／−31）：契约自己把"零默认"再钉一遍（一个域都不发布的后端仍然答 0 条）、六道门的顺序与判决矩阵、`powerOn` 在每一种拒绝下都**不读也不写**、`already-on` 那个字**一次都不写**、真 DISPCC 那个域上的一次写（值是 `before & ~collapse`）、等待在第一次 load 就完成与耗尽 32 次两种结局（超时保留那一次写、不回滚）、`writeRegister` 的三条边界拒绝，以及全树唯一一处 store helper 的文本钉（`test-mh2lm-dispcc-backend.py` 里那条"只许一个计数函数的一条语句"）。三处变异各自当场打红，而且是在**不同的层**：把能力位那道门拆掉（`&&false`）→ C++ 断言 `logged("detail=capability-absent caps=0x1")`（`test.cpp:4386`）；把 `already-on` 的短路去掉、让它照写 → `pw.stores==0&&pw.polls==0&&!pw.transitioned&&pw.completed&&!pw.timedOut`（`test.cpp:4680`）；把 on-test 放松成只看 bit31 → 连编译都没到，源码文本钉 `disp_original.count('kIOQcomGdscOnMask') == 3` 先红（「这个判据只许写一次、只许这么用」本身是被钉住的）。变异在 `/tmp` 的影子树上做（整树符号链接、只替换被改的那一份），仓库工作树一个字没动，三处改完复跑仍是 PASS。
- **审计器** `scratch/artifact-0128/audit-clock-log.py` 的 `--c5-02`（蕴含 `--c5-01`，并把形状账目从一条 decode 改成两条）：`check_domain_power` 要求整轮**恰好一次**尝试、落在绑定与查询之间、夹在两处同值解码之间；成功分支要 `before` 的 bit31/bit1 都不立（`HW_CONTROL` 必须清）、`control == before & ~1`、`stores∈{0,1}`、`polls∈[1,32]`（`already-on` 除外：`stores=0 polls=0 before==after completed=1`）、`reads` 小于查询的 `reads`；`cold-transition` 要 `stores=1 completed=1`，`no-completion` 要 `stores=1 polls=32 completed=0`；`after` 与查询行同一个 `raw` 的 on-test 一致。收尾行按新形核 `attempts`／`powered`／`transitions`／`writes==stores`，并与诊断终行的 `writes` 交叉核对（C5-02 时代允 0～1，C5-01 时代仍然只许 0）。拒绝分支要 `stores=0 polls=0`、`evidence='refused'`。
- **合成环** `scratch/artifact-0128/make-c5-02-ring.py`：以 0169 真环为底改出 30 只环——三个接受态（继承、冷切换、被边界位拒绝）＋ 27 个只坏一处的变体（能力位、供电、归属、拒绝理由、缺上电行、两次上电、上电跑到绑定之前／查询之后、缺门、冷切换却不写、写的值不对、写两次、轮询越界、已经 on 却写了、超时却报完成、`after` 仍在 off、`after` 抖动、硬件控制位、收尾四个计数各错一处、`reads` 不减、终行 `writes` 撒谎、拒绝行自称完成、上电行印成 ERROR）。三处接受态都是**由真环的原文派生**的：字段来自 0169 自己的行，只有这个 boot 不会产生的那个分支（冷切换）按 C5-02 的时序推出来。
- **自检** `scratch/artifact-0128/selftest-c5-02-auditor.py`：`PASS - 30 variants and 4 scope checks`。非冗余：`--c5-01` 与 `--c4-09` 都拒这一轮的环（前者因为环里多了一次它不该有的尝试、后者因为域行不是它预言的），而真的 0169 环在 `--c5-01` 人格下照旧通过；证据只认冷切换那一只（`card_evidence=True`），继承与被拒两只都只报机制、不报切换。
- **打包门** `out-bs/mk16k-0170.sh`：9 个符号（上一轮的 7 个＋`IOQcomDispCC::powerDomainOn`＋`IOQcomDispCC::registerWrites`，后者是 const，名字带 `K`，与门里已有的 `IOQcomRPMhBCM::holds` 同形）＋ 8 条字面量（发布行换成 `writes=%llu`、上电行、`already-on` 与 `cold-transition` 两个完成词、收尾行的新形，其余三条照旧）。两个新符号的名字用一个只含声明的 arm64 TU（`-target arm64-apple-ios14.0 -c` 后 `llvm-nm-19`）复核过，与本门里的两行逐字相同。`writeRegister` 不进符号门：它的两个调用者都在定义它的那个翻译单元里，别的单元绑不到它。字面量门里两条完成词按**字面量本身**钉（`already-on`／`cold-transition`），不是 `detail=already-on`：`detail=` 长在上电行的格式串里、由 `%s` 填，那一串字在产物里根本不存在。门只能在新产物上验，所以它在 0170 内核（`6a86d368…`，18,109,608 B）到手之后才逐条数过：9 个符号各 1 次、8 条字面量各 1 次，一处不缺；`writeRegister` 在符号表里在（2 处）但不在门里，与设计一致。同一颗内核的 CI 构建树里，这一卡动过的四份源码与仓库 HEAD 逐字节相同（`IOQcomClock.cpp 6f9ac005…`／`.h 0590c226…`／`IOQcomDispCC.cpp f1b04050…`／`.h 7b8e9ccc…`），所以环上的差异只能来自这一卡的代码。

#### 0170 实机证据

`logs/sweetlog-0170-0.bin`（`68ae12c0…`，4,198,400 B，`total=358049`／`flush_sequence=16`／未回卷，4330 行）跑 C5-01 那九条旗标再加 `--c5-02`（十旗标链）一次 rc=0：`clock_error=0`、`error_inventory` 空、`clock_warn=5`（四条 C6-01 列表拒绝＋这一卡那一条主动拒绝）、`clock_lines=139`；全环唯一的 `[ERROR]` 仍是第 388 行 C4 自测超限那条，与 0169 同一行同一句。上面那张表的八处**逐字命中**（拒绝行在第 443 行），审计器自己写下的判决是：

```
verdict.clock_domain.power = {"detail":"already-on","before":"0xf822f000","after":"0xf822f000",
 "control":"0x0","stores":0,"polls":0,"reads":6,"transitioned":false,"completed":true,
 "evidence":"inherited-on","card_evidence":false}
```

`card_evidence: false` 是审计器给出的答案、不是写文档的人的措辞；`verdict.clock_domain.pass` 是 `{"domains":1,"queries":1,"refusals":1,"detail":"inherited-on","writes":0}`，`mmio_writes` 一栏的判词仍是"至多一次 store、且只在该字自己说关闭时"。

与 0169 的环按时钟行**集合**差分（不是逐行位置，两个 boot 的行序本来就交错），时钟行 137→139：变化只有下面六行，外加一条由这一卡自己造成的解码行，没有第七处。

| 差异 | 0169 | 0170 |
| --- | --- | --- |
| 发布行 | `caps=0x1 … owned=0 writes=0` | `caps=0x101 … owned=1 writes=0` |
| 绑定行 | `caps=0x1 owned=0` | `caps=0x101 owned=1` |
| 新增上电行 | 无 | `detail=already-on before=0xf822f000 after=0xf822f000 control=0 stores=0 polls=0 reads=6 transitioned=0 completed=1` |
| 查询行 | `owned=0 … reads=6` | `owned=1 … reads=7` |
| 收尾行 | `detail=read-only-reference … writes=0` | `detail=inherited-on … writes=0 attempts=1 powered=1 transitions=0` |
| 门（进门前的现场确认） | 3 条同值解码 | 4 条同值解码（多出来的那条紧贴拒绝行前两行，第 441 行） |

设备答的字段一个也没变：`verdict=on`、`raw=0xf822f000`、`access-raw=0x80000003`、`pwr=1 dev=1 hwctl=0 ovr=0 col=0 inh=1`、`enable=1`；拒绝行 `cc1:0x1 … result=-536870160 detail=domain-not-published reads=0` 与 0169 逐字相同。多出来的那条解码印的是 `planID=C2`，因为进门前那次现场确认走的是 GCC 自己的解码路径——**它由这一卡造成，标签却属于 GCC**，读环的人需要知道这一点，否则会以为多了个时钟使用者。全环 `writes=0`：这一趟开机向任何窗口一个字都没写。

**这一只环证不到什么**，这比它证到什么更值得写下来：`stores=0` 意味着"写一次、只清塌缩位、按 on-test 有界等待、超时保留那一次写、不回滚"这一整段在真机上**一次都没有执行过**，它目前只有主机夹具与变异记录的支持。环能证的是机制的另一半——能力位与归属按这一卡自己的表发布、六道门按序通过、访问时钟被当场重读两次且同值、owner 认字之后判定"已经是 on"而一个字节不写、收尾计数自洽（`attempts=1 powered=1 transitions=0 writes=0`）。

两个 boot 的整环行数 4031→4330 差 299 行，与时钟无关：多出来的是 `SWEET AKS`（+81／+29）、`exec xpcproxy`（+22）、`hfs_clonefile`（+16）、`exec bluetoothd`／`fairplayd.H2` 这些用户态进度行——这一次开机在用户态走得更远，时钟表面没有跟着变。

#### 实机结论：受阻（缺冷态样本），已由 0170 的环记录

本卡要的是"从明确关闭状态执行 on"，而这个 boot 第一次看那个域时它就是开的：`inh=1`、`raw=0xf822f000`（bit31 立着、bit0~2 全清）、`col=0`。0170 于是走到 `detail=already-on`／`stores=0`／`transitioned=0`、收尾 `detail=inherited-on … attempts=1 powered=1 transitions=0`——这正是卡里那句"**若只能观察继承 On，不能判此卡通过**"指向的情形：机制可以从头到尾看一遍，但"驱动把一个原本关闭的域打开"这件事没有发生，也没有被观察到。**结论是受阻，不是通过**；这份结论现在以环上六行的形式存在，而不是一句断言。

要拿到冷态样本只有两条路，代价不同：

1. **换一个该域仍处于塌缩状态的 boot**（例如由 iBoot 或某个更早的固件阶段决定关着它的那一种启动路径）。不动一行代码，也不动卡序；需要的是找到并记录那条路径，而不是在本树上猜。
2. **先关掉再打开**：即把 C5-03 的那次塌缩写放到本卡之前。这会在同一张卡里叠两次动作（先 off 再 on），违反"一轮一件事"；而且"关一个继承来的、可能仍有使用者的域"本身正是 C5-03 的前置条件要挡的东西。若选这条，正确做法是把 C5-03 提上来单独做一轮（它自己的实机检验就是"记录使用者退出证据后执行 off"），成功之后再由一轮纯粹的 on 收口 C5-02——两轮，不是一轮。

两条路都还开着，第一条现在有了一次真实的否证：0169 与 0170 两只环都是在同一个显示流水线树里起机的，两次都看到该域已开，所以"换一条启动路径"这条不是没有希望，而是**还没找到**——它需要另一条 boot 路径的实证，不是在本树上再推一次。

本卡状态**停在受阻**（不是通过、也不是失败）：代码、主机夹具、审计器人格、合成环、打包门全部就位，0170 也把这个 boot 能给的答案（继承态、零写入、`transitions=0`）完整印在了环上。要动的下一步在 C5-03 那一侧，或者在那条"仍塌缩"的启动路径上。

### C5-03 关闭自己取得的本地 GDSC

状态：**0171 实机收口——代码、主机夹具、审计器、合成环、打包门全部就位，环上印出的是一行带名字的拒绝，不是一次塌缩。** 排序按 0170 受阻后选的那条路：把本卡的塌缩写提上来先做，因为它要的正是 C5-02 缺的那个冷态。做完之后的结论与期望相反——**本板上这个塌缩没有合法窗口**，所以这一卡的正确收口形态不是"关掉了一个域"，而是"把拒绝的原因印成一行"。这条结论同时把 C5-02 两条出路里的第二条关掉了（理由在下面 §为什么本板上没有合法窗口 里，并且不依赖 0171 的环就能判）。

- **目标**：在全部使用者停止后关闭一个由驱动拥有的域。
- **前置**：C5-02（本卡与它互换顺序：先有下的方向，再谈"从关闭态上电"）；该域的 DMA／IRQ／clock／reset／隔离退出合同均已明确并可执行。
- **需求与边界**：只该域的关闭；有共享者、继承保护或状态未知时拒绝。最后一个 clock 引用消失不直接授权掉电；不顺带降低共享供电票。
- **本地检验**：未停止 DMA／仍有域引用时拒绝；类型特定顺序、超时保留；掉电后禁止域内读写。
- **实机检验**：记录本域使用者退出证据后执行 off，观察该类型关断状态；用 C5-02 恢复到允许状态。共享 rail 未掉电不作为失败。
- **预期结果**：该 GDSC 的关断合同闭合，不能推广为整条供电 rail-off。
- **失败归属**：C5-03 quiesce／isolate／power-off-wait。

#### 为什么本板上没有合法窗口

三份源码把这件事钉死了，而且都不需要一次开机来判：

1. `<arm/SweetMDSSClock.inc>` 第 84-88 行把 GDSCR 当**硬前置**：显示客户端在每一次时钟与像素动作之前都先看这个域的状态字，它不是可选的依赖。C5 的诊断趟跑起来的时候，MDSS 已经在扫描输出了。
2. `<arm/SweetMDSSLifecycle.inc>` 第 58-59、829、837 行在挂起路径上也**保留**共享核心供电；这条流水线的设计意图就是"核心域不随面板状态起伏"。
3. 因此在这棵树上，调用者能拿出的 `stopped` 最多是 0：没有人能替显示侧声明"DMA 停了、中断遮了、时钟票撤了、复位也做了"。而 `stopped` 不满 `0xf` 的声明，在门里、且在能力字之前就被拒。

结论不是"暂时没做到"，而是"在现有树里做不成"：真要落那一次 store，就是在 MDSS 正在扫描输出的时候把核心域拉塌，VBIF／总线会当场停住，帧扫不完、环也写不出去。所以 0171 的正确产物是一行带理由的拒绝，而不是一次塌缩。审计器也因此把这一趟出现 `cold-collapse` 判成 `unexpected`：那不是本卡挣到的证据，而是"有东西停了显示"或"这一趟跑在了它不该跑的位置"，两种都该被读环的人按名字打回。

#### 塌缩的边界（0171 落地）

下的方向不是把上的方向取反，而是同一套门 + 一份调用者声明，加一条自己的阶梯：

- **能力字**：`kIOQcomDomainCapPowerOff`（bit 9）进了 DISPCC 那张表，`caps` 由 `0x101` 变 `0x301`。这是本卡唯一"打开"的能力，它宣告"这个域可以被请求关闭"，不宣告"驱动能自己决定什么时候关"。
- **门序**（`admitDomainWrite`，用 `phase` 区分方向）：下的方向在共享门**之前**插五道自己的门，因为它们的输入是调用者的声明，而声明要先于"这个域是什么"被称重——`users-present class=%s`（问注册表：owner 声明的 `userClass` 现在有没有活的服务实例，`Busy`）→ `quiesce-absent`（缺声明按最严读数，`BadArgument`）→ `quiesce-incomplete stopped=%#x want=%#x`（只停了一部分不许穿过，`NotReady`）→ `users-unknown`（"数不清"与"数出来有人"是两件事，`NotReady`）与 `users-remaining users=%u`（`Busy`）。之后才是共享的 `capability-absent`／`supply-absent`／`supply-unknown`／`not-owned`／访问时钟的现场重读／owner 的开关。每一条拒绝都印 `result=%d detail=%s stores=0 polls=0`。
- **owner 的阶梯**（`IOQcomDispCC::powerDomainOff`）：先认两个边界位（`hardware-control`／`software-override` 各自拒绝，一个字节不写），再认"已经关了"（`(raw & kIOQcomGdscOnMask) != kIOQcomGdscPowerOn` 即 `already-off`，`completed=1 transitioned=0 stores=0`），否则 store `raw | SwCollapse`——只置塌缩位，其余位原样保留——然后按同一个预算等 32 次、从第二次起每次前 `IOSleep(1)`，用 off-test 判完成；超时保留那一次 store 并报 `no-collapse`／`NotReady`，不假装字退回去了。
- **`polls=1` 不是"关得快"的证据**：我们自己的 store 置了塌缩位，off-test 在下一次 load 就成立。所以这个数只能说"读回与请求一致"，不能说域已经真的塌缩；环上看不出后一件事，因为窗口里没有任何字能证明 rail 掉了。
- **不做什么**：不撤时钟票、不降共享供电票、不把"最后一个 clock 引用消失"当成掉电授权、不声称"掉电后域内读写被禁"（本树没有可执行的入口来强制它，只能由调用者合同与下一轮证据承担）。这四条与卡里的边界逐条对应。
- **失败归属**：`no-collapse` 属 power-off-wait（超时保留写）；`quiesce-*`／`users-*` 属调用者合同；两个边界位属隔离／硬件控制已接管。

#### 行形（0171 环上的九处）

| 时刻 | 行 |
| --- | --- |
| 发布（`publishDomains`，每 boot 一条） | `SWEET CLOCK: planID=C5 resource=cc2:0x3 owner=dispcc phase=domain-publish result=0 gdscr=0x3000 caps=0x301 supply=0x1 access=cc1:0x1 owned=1 writes=0` |
| 绑定 | `SWEET CLOCK: planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-bind result=0 generation=1 gdscr=0x3000 access=cc1:0x1 supply=cx caps=0x301 owned=1 reads=0` |
| 门（上电前，走 C2 行） | `SWEET CLOCK: planID=C2 resource=cc1:0x1 phase=decode result=0 detail=parent-rate-unknown enable=1 off=1 raw=0x80000003 known=0` |
| 上电（整轮一次） | `SWEET CLOCK: planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-power result=0 detail=already-on before=0xf822f000 after=0xf822f000 control=0 stores=0 polls=0 reads=6 transitioned=0 completed=1` |
| 门（查询前，走 C2 行） | 同上第二条解码，同值 |
| 查询 | `SWEET CLOCK: planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-query result=0 verdict=on pwr=1 dev=1 hwctl=0 ovr=0 col=0 inh=1 owned=1 supply=cx access=cc1:0x1 enable=1 access-raw=0x80000003 raw=0xf822f000 reads=7` |
| 塌缩（本卡，整轮一次，紧跟查询） | `[WARN] SWEET CLOCK: planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-off result=-536870187 detail=users-present class=SweetMDSS stores=0 polls=0` |
| 刻意拒绝（探一个不发布的域） | `[WARN] SWEET CLOCK: planID=C5 resource=cc1:0x1 consumer=sweetclock-diag phase=domain-bind result=-536870160 detail=domain-not-published reads=0` |
| 收尾 | `SWEET CLOCK: planID=C5 consumer=sweetclock-diag phase=domain-done result=0 detail=inherited-on domains=1 queries=1 refusals=1 writes=0 attempts=1 powered=1 transitions=0 off-attempts=1 off-refusals=1` |

前六行是 0170 的环逐字印过的（除发布／绑定行的 `caps` 由 `0x101` 变 `0x301`）；后三行是本卡新加的，0171 的环已逐字印出。三处换形要说清：**发布行与绑定行**只多了 bit 9；**收尾行**长出 `off-attempts`／`off-refusals` 两个计数而**没有** `collapses` 列——这一趟挣不到那次塌缩，一个"关了几次"的列会诱导下一个读环的人把它当成果；**整轮仍然只有两条 `planID=C2` 解码行，不是三条**——下的方向的拒绝发生在能力字之前，所以访问时钟的现场重读根本没被走到。这条差别本身就是"下的方向被挡在哪一层"的证据。

#### 落地证据（代码、夹具、变异、审计器、打包门）

- **代码**：八个文件、＋667／−98 行，全部落在既有的两个 owner 与两个头里，没有新文件、没有新 MMIO 窗口。`IOQcomClock.h` 长出 `IOQcomDomainQuiesce`（`stopped`／`users`）与五个门名常量、`IOQcomDomainInfo` 长出 `userClass`、控制器长出默认返回 `Unsupported` 的 `powerDomainOff`、句柄长出 `powerOff`、provider 长出 `setDomainPowerOffInternal`；`IOQcomDispCC.{h,cpp}` 长出那条 override 与 `caps=0x301` 的表项。表的字段与设备无关，环上换的只是驱动自己声明的字。
- **主机夹具** `tools/tests/test-mh2lm-clock-domain.py`（九段）：①活的服务实例挡在前面（`IOService::publishedServices()` 里真放一个 `SweetMDSS`，断言它 `refs==1` 后才摘）；②`quiesce=NULL` → `BadArgument`／`detail=quiesce-absent`；③只停了三个位 → `NotReady`／`detail=quiesce-incomplete stopped=0x3 want=0xf`；④`users=0xffffffff` → `NotReady`／`detail=users-unknown`；⑤`users=2` → `Busy`／`detail=users-remaining users=2`；⑥两个边界位各自的拒绝恰在 bit0／bit2 上（`0x80000002`／`0x80000004`）；⑦`already-off` 的三种字（`0x0`／`0x80000001`）都不写；⑧`cold-collapse` 一次 store、`polls=1`；⑨`no-collapse` 耗尽 32 次、保留那一次 store、`31*1000` 微秒真的睡过、返回 `NotReady`。收尾账目要求 `on==3 off==2`、无多余行。
- **变异**：十五次运行、十二处独立变异，全部当场打红，分布在两层。门层五处（拆掉 `users-present`／`quiesce-absent`／`users-unknown`／`users-remaining`／`quiesce-incomplete`，各自换成 `if (false)`，红的分别是活实例断言、`BadArgument` 断言、`NotReady`／`Busy` 的判决表、以及那条 `phase=domain-off result=…` 的行文本）；owner 层七处（去掉 `already-off` 的短路、store 不保留其余位、等待预算改成一次、把耗尽当成功、只跳 `hardware-control`、两个边界位全跳、超时回滚那次 store、把 `already-off` 记成 `transitioned=1`）。**其中两处跑了两遍**：「等待预算改成一次」与「耗尽当成功」第一次的文本替换落在了**上电**那条同构的循环上（同一个写法在两个方向各有一份），打红的是上电断言 `powerOn(&pw)==kIOReturnSuccess`╱`NotReady`；改成只改塌缩函数本体之后，红的才轮到 `stores==1 && polls==32 && timedOut && !completed` 与下方向的 `NotReady`。替换落错地方这件事本身就是证据：两个方向的循环是同一个形状，否则不会错。影子树（整树符号链接、只替换被改的那一份）里做，每处改完把四份源文件重新拷回再动下一处，仓库工作树一个字没动。
- **审计器** `scratch/artifact-0128/audit-clock-log.py` 的 `--c5-03` 人格（蕴含 `--c5-02`／`--c5-01`）：`check_domain_off` 要求整轮**恰好一条**塌缩行、落在查询之后、`consumer` 是这一趟，拒绝行必须带 `stores=0 polls=0` 与**与服务相称的 IOReturn**（`users-present`／`users-remaining` 是 `-536870187`＝`kIOReturnBusy`＝`0xe00002d5`，`quiesce-incomplete`／`users-unknown` 是 `-536870184`＝`kIOReturnNotReady`＝`0xe00002d8`，`quiesce-absent` 是 `-536870206`＝`kIOReturnBadArgument`＝`0xe00002c2`——词与码是同一个答案，说成两件事就是自相矛盾。这张表的第一版把 Busy 与 NotReady 的码对调了，是 0171 的环把它改回来的，见下一节）；成功分支要 `control == before|1`、`(control & 0xfffffffe) == before`、`stopped==0xf`、`detail=='cold-collapse'`、`completed==1`；`already-off` 要 `stores==0`／`polls==0`／`before==after`；`no-collapse` 要 `stores==1` 且 `polls==32`、`transitioned=1`。收尾行另算 `writes == power.stores + off.stores`。
- **合成环** `scratch/artifact-0128/make-c5-03-ring.py`：从 0169 的真环长出两只 0171 环（`board`＝显示服务活着、`partial`＝声明只停了一半），另有 20 个必须被拒的变体（`caps` 没长 bit9、两条塌缩行、塌缩落在查询之前／收尾之后、`consumer` 不对、成功态带拒绝码、拒绝行带 store、`cold-collapse` 的 `control` 不许保留原字、`already-off` 却 `transitioned`、收尾计数与行不符、出现 `collapses` 列……）。自检 `selftest-c5-03-auditor.py` 印 `PASS - 22 variants and 4 scope checks`，并证非冗余：`--c5-02` 与 `--c5-01` 都拒这一轮的环、`--c5-03` 拒 0170 的真环、`--c5-02` 仍收 0170。
- **打包门** `out-bs/mk16k-0171.sh`：10 个跨翻译单元符号（新增的是 override 的 mangled 名 `__ZN12IOQcomDispCC14powerDomainOffEjP17IOQcomDomainPower`，用 clang++ 只含声明的小 TU 复核过长度前缀与参数个数，不是手写猜的）＋12 条字面量（新增两条塌缩行格式串、`users-present`、`SweetMDSS`，并把收尾行按新形钉死）。拿 0170 的内核干跑这个脚本，符号门当场报 `kernel is missing __ZN12IOQcomDispCC14powerDomainOffEjP17IOQcomDomainPower`——门是活的，不是抄一遍就算过。

#### 0171 实机证据

产物侧：`logs/xnu-kernel-0171.gz` 里是四个成员（`./`、`./kdk-libs/`、`./kernel.development.mh2lm.link/`、`./kernel.development.mh2lm`、`./SHA256SUMS`），内核 18 110 152 字节（0170 是 18 109 608，＋544）、`fc0e677ec568b7ca9a7ee4333a300899b6a9f7ec6b372cf5b1187203384a7377`，与包内 `SHA256SUMS` 逐字相同。`logs/xnu-buildtree-0171.gz` 里四份源文件与本仓库 HEAD 逐字节相同（`IOQcomClock.cpp` `b6a4a799…`、`IOQcomClock.h` `d620210f…`、`IOQcomDispCC.cpp` `8dc212ac…`、`IOQcomDispCC.h` `06d2a4ad…`），所以这一轮的环只说这一轮的代码，不是"大概那棵树"。

打包门在本轮产物上逐条重数过，不是拿上一轮内核干跑：10 个符号各出现**一次**（含新钉的 `__ZN12IOQcomDispCC14powerDomainOffEjP17IOQcomDomainPower`），12 条字面量全部命中——两条塌缩行格式串（拒绝形带 `stopped=%#x`、成功形带 `completed=%u`）、裸词 `users-present` 与 `SweetMDSS`、以及按新形钉死的收尾行；产物里的 `collapses` 只出现在无关符号 `_object_collapses` 里，收尾行确实没有这一列。能力字**不**靠字面量门：两行都印 `caps=%#x`，`0x301` 是驱动表里的值，字面量门在这里什么都证不了，只能由环证——这正是 0171 要做的事。镜像 `boot-16k-0171-gpioirq-panel-pipeline.img`（35 545 088 字节，`a50ec6f4…`，与 `…-dispcc.img` 同字节）；固件仍是 `out-bs/panel-uefi-0121a14-bootargs608/kernel-panel.blob`（`27e7a1d1…`，1 987 136 字节，`MHPANEL1` 在嵌套驱动卷里），boot args 605 字节，DT 与 0170 同一份（`8d69b945…`，24 652 字节）——这一卡不动固件也不动 DT。

环 `logs/sweetlog-0171-0.bin`（4 198 400 字节，`9a890b66…`，头 `total=342337`／`flush_sequence=8`／4 MiB 未回卷，4 152 行）跑 `--c2-03 --c4-01 --c4-02 --c4-04 --c4-05 --c4-06 --c4-08 --c4-09 --c6-01 --c5-03` 十面旗标一次 rc=0（`--c5-03` 蕴含 `--c5-02`／`--c5-01`）：`clock_error=0`、`error_inventory` 空、`clock_warn=6`（四条 `planID=C1` 的列表走查拒绝——`parent-clock-absent` 一条、`domain-absent` 三条；这一卡的 `domain-not-published` 一条；以及本卡新打印的 `users-present` 一条）、`clock_lines=140`。四项逐条落地：

1. **能力字**：发布行 `caps=0x301 supply=0x1 access=cc1:0x1 owned=1 writes=0`，绑定行同 `caps=0x301 owned=1` —— bit 9 被声明、被引用，且没有把 bit 0／8 挤掉。
2. **塌缩行恰好一条、紧跟查询**：`[WARN] SWEET CLOCK: planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-off result=-536870187 detail=users-present class=SweetMDSS stores=0 polls=0`。审计器把它读成 `evidence=refused`、`card_evidence=true`、`unexpected=false`，`note` 是"门点了一个活着的共享者 SweetMDSS"。**这一行就是本卡要的东西**：拒绝正确、理由有名字、一个字没写。
3. **收尾行** `… detail=inherited-on domains=1 queries=1 refusals=1 writes=0 attempts=1 powered=1 transitions=0 off-attempts=1 off-refusals=1`，没有 `collapses` 列：这一趟试了一次、被拒一次，挣不到那次塌缩，所以不给它一列。
4. **全环零写入、两条解码行**：`mmio_writes` 判决是 `none`，每条 C2 行 `writes=0`；`planID=C2` 解码行与 0170 同样两条，没有因为加了下的方向而变成三条。

与 0170 的环逐行差分把"只动了这一卡"钉住：C5 行 6→7（多的正是那条拒绝），整环 139→140 行、`clock_warn` 5→6，而 `clock_phase_counts_card` 一个字没变；**上电行与查询行与 0170 逐字相同**（`already-on`、`stores=0 polls=0 reads=6`／`reads=7`）。查询行没有多出一次访问时钟重读，是下的方向被挡在能力字**之前**的直接证据——`polls` 根本没被走到，`stores` 自然还是 0。

**这一轮也抓到了我自己的一个错，而且只有真环能抓到。** `--c5-03` 第一次跑这只环时在 `check_domain_off` 里当场断言失败：`('-536870187', 'users-present')`。错的不是代码，是我写的码表——`0xe00002d5` 与 `0xe00002d8` 被我对调了：`kIOReturnBusy` 写成 `-536870184`（那其实是 `kIOReturnNotReady`），`kIOReturnNotReady` 还写成了根本不存在的 `-536870189`（那是 `0xe00002d3`）。来路也值得记：这两个数是拿 0170 环上"`-536870184` 出现四次"反推的，而那四行是 C6-01 的列表拒绝，不是本卡的门。权威在 `iokit/IOKit/IOReturn.h`（`iokit_common_err` 只置 `0xe0000000`）：`0x2c2→-536870206`（BadArgument）、`0x2c7→-536870201`（Unsupported）、`0x2d5→-536870187`（Busy）、`0x2d8→-536870184`（NotReady）、`0x2f0→-536870160`（NotFound）。合成环生成器与审计器**共用同一张表**，所以 22 个变体的自检一路全绿也发现不了——两边一起错就是自洽；改了两处之后三份自检（43／30／22）仍然全绿、真环 rc=0。合成证据不自证，这就是账。顺带说一句：仓库里 `06-display.md` 第 51 行早就把 `-536870184` 标成 `NotReady`，反证一直在文档里，是我建这张表时没有先核它，而是拿另一张卡的拒绝行去反推。

**这一卡不解除 C5-02 的受阻**：它证的是下的方向的门与阶梯挡住了不该发生的事，不是"域真的塌缩过"。冷态样本还得从那条"该域仍塌缩"的启动路径上取。真正的下一步在显示侧：一个 stop／quiesce 合同（C6／PD4 的地界）——只要它存在，本卡的门就会放行一个完整的声明，那时 `off-attempts` 与 `off-refusals` 才会分开，`polls` 也才第一次有意义。

### C5-04 修改一个固定父源的 divider

状态：**0172 落地并已收口（两个合法编码之间往返一次，四笔 store，复原读回与到达字逐字节相同）。** 一句话结论写在最前面：**这一卡能动的是编码，不是频率。** 样本的 root 在本树上没有任何已验的开启路径，走线也仍指着晶振，所以行上那个 `to-hz` 是它自己读回的字段算出来的，没有任何下游见过这个分频值；这一卡证的是"请求→字段→派生值"这条链在同一个字段上闭合，不是"这个时钟真的跑在 9.6 MHz"。

- **目标**：让一个独占样本在两个合法整数分频值间切换。
- **前置**：所属 CC 门控已验；divider 样本卡、停止条件、父源及足够且被保留的供电已确认。
- **需求与边界**：只一个 divider 编码类型，父源和 PLL 不变；先用停止后修改方式，不声称 glitchless。新增 setRate 能力仅覆盖该样本允许范围。
- **本地检验**：编码／rounding、非法范围、共享者拒绝；读回必须由实际字段重算，不能只回显请求值。
- **实机检验**：停用样本、设置分频、按已验路径开启，记录实际字段及派生频率；有独立频率测量时附测量，否则只证明配置和运行条件。
- **预期结果**：该 divider 的受控频率配置可用。
- **失败归属**：C5-04 rate-selection／divider-write／recalc。

#### 样本与编码（0172 落地）

**只有一行**：`gcc_pdm2_clk_src`（`cc1:0x5`，Pdm 窗口 offset `0x010`，落成 `gcc:0x133010` CMD 与 `gcc:0x133014` CFG）。它是全树唯一既声明 `kIOQcomCapSetRate`（`caps` 由 `0x3` 变 `0x403`：`QueryConfig|QueryRate|SetRate`）又有固定父源表的行：`hid_width=5`、没有 M/N/D、`gcc_parent_map_0`（vendor `gcc-sm8150.c` 第 566-580 行：`cmd_rcgr=0x33010`、四个 parent、`CLK_SET_RATE_PARENT`）。每一行都带 `kSnapshotPdm2SrcCmd` 的启动快照，所以"这个 boot 到达时那个字是什么"与"这一趟把它改成什么"是两个都能回读的事实。

**两个合法编码，没有第三个**：`gccRateTable` 只有两行——`{19.2 MHz, div=0, "bypass"}` 与 `{9.6 MHz, div=3, "div2"}`。中间值不是四舍五入，是 `rate-unsupported` 拒绝：这一卡的范围就是这两个字段值。派生公式与 `copyClockState` 逐字段一致（`div ? parent*2/(div+1) : parent`，即 vendor `clk_rcg2_calc_rate` 第 241-250 行），**vendor 的 ftbl 行不当证据用**——同一字段值它和公式对不上，所以频率永远由字段重算，从不查表。

#### owner 的门：按信任顺序排，最后一步才是写

`IOQcomGCC::setClockRate` 的顺序是身份→类型→映射→现场字→请求→握手→读回，每一道拒绝都带名字与 `stores=0`：

| 顺序 | 拒绝 | 返回 | 说明 |
| --- | --- | --- | --- |
| 1 | `no-such-clock` | `NotFound` `-536870160` | 这张表里没有这个 local ID |
| 2 | `not-rcg` | `Unsupported` `-536870201` | 分频只对 RCG 有意义 |
| 3 | `not-mapped` | `NotReady` `-536870184` | 窗口没映射，一个字节不读 |
| 4 | `cmd-read-failed`／`cfg-read-failed` | `NotReady` | 现场两个字读不到就什么都不判断 |
| 5 | `mode-unsupported`／`src-invalid` | `Unsupported` | 不是 M/N/D 之外的整数模式、或者 mux 指向表外的源 |
| 6 | `parent-not-fixed` | `Unsupported` | 父源不是 XO／XO4：**这一卡不改父源，也不猜它的频率** |
| 7 | `update-pending`／`root-enabled` | `Busy` `-536870187` | 块正在握手中、或者这个 boot 把 root 留着了；等一等再来是合法的 |
| 8 | `rate-unsupported` | `Unsupported` | 不在两个合法编码里 |
| 9 | `already-encoded` | 成功，`stores=0` | 请求的编码已经在位：**写一次不存在的改动比不写更糟**，`to-hz` 就是到达值 |
| 10 | `state-changed` | `Busy` | 决定所用的那一个字被重新读了一遍；两次读之间硬件动过就停 |
| 11 | `cfg-store-failed`／`update-store-failed` | `NotReady` | 两个 store 各自的失败 |
| 12 | `update-timeout` | `NotReady` | 512 次 × 1 µs 轮询 update 位耗尽（vendor 是 500 次）；**那次 store 留着、不重试、不回滚** |
| 13 | `readback-diverged` | `IOError` `-536870199` | 读回的 CFG 不是写进去的那个值，或者同字里的 sel／mode 跟着动了 |

写入沿用 vendor 的顺序：先 CFG 的 divider 字段（`newCfg=(cfg&~0x1f)|newDiv`，sel 与 mode 原样保留），再 `CMD_UPDATE`（`nowCmd|1`），再等硬件把 UPDATE 自己清掉。行上的 `div=%u->%u`、`cfg=%#x->%#x`、`cmd=%#x` 全部来自读回，`to-hz` 由读回的 `backDiv` 重算并显式与请求值分开——**"读回必须由实际字段重算，不能只回显请求值"这一条是代码的合同，也是夹具 `readback-diverged` 那一个用例钉的东西**：设备模型吞掉 CFG 的那一版，请求值与读回值会分岔，于是返回 `IOError` 而不是带着一个漂亮的行成功。

#### provider 的门在这一卡上是"代码有、环上没有"

`setClockRateInternal` 的门（`controller-absent`／`descriptor-absent`／`descriptor-malformed`／`capability-absent`／`pinned-clock`／`shared-clock`／`busy-holder`）在这一趟**一条都走不到**，因为诊断**不带 consumer 句柄**、直接调内部路径。这不是绕门，是硬件决定的走法：没有任何后端实现 `enableClock`，`admitInternal` 对 `cc1:0x5` 会在 `domain-absent` 停下（这一行进树时没有域行），所以带了句柄必然被拒、也就永远到不了 owner。于是这一卡的诚实表述是：**句柄那一侧的门一个都没松，本卡只是没有新增消费者**；那七条拒绝留在夹具里逐条验，环上不该出现。

#### 为什么样本是停着的，以及因此证不到什么

样本来时的 CMD 是 `0x80000000`（`ROOT_OFF` 立着、`UPDATE` 与 `ROOT_EN` 都清），CFG 是 `0x100000`（`HW_CLK_CTRL` 立着、divider 0、sel 0 = XO）。`root-enabled` 那道拒绝就建在这上面：**如果这个 boot 把 root 留着了，这一卡拒绝而不去动一个正在跑的 divider**——"先用停止后修改方式，不声称 glitchless"这句需求因此在代码里是可执行的，而不是一句注释。

代价是这一卡证不到频率，而且不是"暂时没测"，是两条路都关着：

1. **没有开启路径**：`enableClock` 在本树上没有任何实现（C5-05 那一侧才谈 RCG 的 parent-map 与 update 握手），所以"按已验路径开启"这句话没有落地处。
2. **没有测频路由**：C2-08 的 debugcc 计数器只给 `gcc_xo_div4_clk` 编过号，这一行的 debug mux 编号本树没有，所以即使 root 能开，也没有已验的测频路由可走。

于是卡里那句"有独立频率测量时附测量，否则只证明配置和运行条件"，在这一卡上只能落到后者，而且比它更窄：**连"运行条件"都不成立**，因为样本根本没在跑。环能证的是"同一个字段的编码、写入、握手、读回与派生自洽"，不能证"谁因此变快或变慢"。这一句必须留在文档里，否则一只 `stores=4` 的环很容易被读成"频率改了"。

#### 行形（合成环与夹具；真环的对应行见下一节）

一环一采样两请求：前向（19.2 MHz → 9.6 MHz）与复原（9.6 MHz → 19.2 MHz），每次请求两个 store，所以环上四行 `rate-store`。注意 store 行是 owner 在 `controller->setClockRate` 内部印的，因此它们**排在自己的请求行之前**。

| 时刻 | 行 |
| --- | --- |
| 前向第一写 | `SWEET CLOCK: planID=C5 resource=gcc:0x133014 consumer=sweetclock-rate phase=rate-store result=0 stage=rate-divider write=1 value=0x100003` |
| 前向第二写 | `SWEET CLOCK: planID=C5 resource=gcc:0x133010 consumer=sweetclock-rate phase=rate-store result=0 stage=rate-update write=2 value=0x80000001` |
| 前向 | `SWEET CLOCK: planID=C5 resource=cc1:0x5 consumer=sweetclock-diag phase=rate-set result=0 detail=divider-set hz=9600000 from-hz=19200000 to-hz=9600000 div=0->3 cfg=0x100000->0x100003 cmd=0x80000000 holders=0 stores=2 polls=2` |
| 复原第一写 | `… stage=rate-divider write=3 value=0x100000` |
| 复原第二写 | `… stage=rate-update write=4 value=0x80000001` |
| 复原 | `… phase=rate-restore result=0 detail=divider-set hz=19200000 from-hz=9600000 to-hz=19200000 div=3->0 cfg=0x100003->0x100000 … stores=2 polls=2` |
| 账 | `SWEET CLOCK: planID=C5 consumer=sweetclock-diag phase=rate-done result=0 detail=rate-changed samples=1 attempts=2 refusals=0 changed=1 restored=1 skipped=0 stores=4 polls=4 writes=4` |
| 收尾（本卡让它长了一列） | `… phase=diag-done result=0 detail=votes-applied votes=2 … reattempts=1 rates=1` |

`write=` 是 owner 的**终身**计数（`fWrites++` 后取号），不是本次调用的序号：合成环上从 1 连到 4，正是"这四行 store 之间没有别人插进来"的意思。`stores=4` 是这一步自己的计数，`writes=4` 是收尾行对**所有已登记后端**写计数的求和（`registeredWrites()` 遍历每个控制器），两个数在环上必须相等——不等就说明有人写了一笔没落账，或者落了账没写。C5 域那行收尾印在 rate pass 之前，所以它仍是 `writes=0`；**"这一轮 `writes=0`"这句话从 0172 起只对域那一行成立，读环的人不能拿它当整轮零写的证据。** 合成环里每次请求 `polls=2`、账上 `polls=4`；真机的 UPDATE 位在第一读就已清，所以每次请求 `polls=1`、账上 `polls=2`——`polls` 是轮询打破时的序号，不是"等了几次"的估计。收尾那个词也不是本卡挑的：一整个 boot 只有一句台词，ladder 先认票（`votes=`）再认 rate，所以底下还压着票的 boot 印 `votes-applied`，`rate-applied` 只属于"这一趟只有 rate pass 动过笔"的 boot——本树没有这样的环。

#### 本地证据与打包门

- **代码**：四份源文件 `IOQcomClock.h`／`.cpp`、`IOQcomGCC.h`／`.cpp`，`+503/−12` 行，没有新增文件、没有新 ABI、没有第二个 MMIO writer——写仍全部经过 GCC 那个唯一的 `writeRegister`。
- **夹具**：`tools/tests/test-mh2lm-gcc-backend.py` 十三个用例（十二个 owner 答案 + 一趟端到端诊断），跑 `rc=0`。设备模型加了三个机关（`gccRateUpdatePolls`／`gccRateUpdateStuck`／`gccRateCfgIgnored`），分别对应"等多久"、"永远等不到"、"写进去但没生效"：`update-timeout` 那一例要 `polls==512`（把整个预算花光，不是提前放弃），`readback-diverged` 那一例要 `stores==2` 且返回 `IOError`（两个 store 已经发生了，账照样要记全）。
- **审计器**：`--c5-04` 人格里 `check_clock_rate` 核的是——每一次请求恰好两行 store 且先 `rate-divider` 后 `rate-update`、`write=` 连续、CFG 行里的字段等于该行自己声称的 `to-div`、`to-hz` 由 `from-hz`＋`div` 重算（不用行上那个数）、复原回到到达编码、收尾行 `attempts=2*(samples-skipped)`／`changed≤samples-skipped`／`restored≤changed`／`refusals≤attempts`、`rate-skip` 的行数等于 `skipped` 且每条 `result=-536870201`；缺 `rates=` 列的旧环由 `require_terminal` 报**原因**（"这只环早于 C5-04"），不是报一句看不懂的断言。**三处由 0172 真环改正过来**：收尾词按 `votes` 优先的 ladder 判（同一行 `votes=2` 却说 `rate-applied` 的合成环，真环一跑就断言失败）；样本本趟多出的那一次 `phase=decode` 记在本卡账上并从 C2 的计数里减掉，否则按六行表写的形状检查会把它读成一条多余的解码；样本句柄行的 `caps` 在 `--c5-04` 人格下例外到 `0x403`（其余行仍是 `0x3`）。
- **合成环**：`make-c5-04-ring.py` 二十三个变体（一环正样本 + 二十二个应当打红的），`selftest-c5-04-auditor.py` 输出 `PASS - 23 variants, the verdict fields and 3 scope checks`；另三份旧自检（43／30／22）仍全绿，`--c5-04` 隐含 `--c5-03`，而 `--c5-03` 仍收 0171、拒 0172 的环（理由就是没有 `rates=` 列的反向那一条）。
- **打包门**：`out-bs/mk16k-0172.sh` 与 0171 同构，符号门十二条（新增 `IOQcomClockController::setClockRate` 与 `IOQcomGCC::setClockRate` 的 mangle，两个都在本轮源码的编译产物上用 `nm` 核过），C5-04 段十九条字面量（两条请求行形、`rate-skip`、`rate-done`、带 `rates=` 的收尾行，加 `bypass`／`div2`／`rate-divider`／`rate-update`／`sweetclock-rate`／`rate-set`／`rate-restore`／`divider-set`／`already-encoded`／`no-sample`／`no-change`／`rate-changed`／`rate-applied`／`rate-incomplete`）。每一条都在本轮源码拼出的 TU 上逐条数过（四条格式行与 `rates=` 收尾行各一次，`divider-set` 两次，其余至少一次）；0171 脚本里那些更老的收尾行前缀仍然匹配，因为字面量门是子串匹配——**行变长不该让旧门失效**。**已在 `ci-0172` 的真产物上重数**：`kernel.development.mh2lm` 18,126,952 B、`3796e869…`（与构建树 `SHA256SUMS` 相符），脚本 19 段共 106 个符号与 445 条字面量在 `llvm-nm-19` 的符号表和产物字节里逐条命中（新增的两条 mangle 与 C5-04 段十九条字面量都在其中），打包 `RC=0`。第一版是真跑红的：`writeRegister` 多了 `plan`／`phase` 两个参数，mangle 从 `…EjjjPKcS1_` 变成 `…EjjjPKcS1_S1_S1_`，两条写行字面量也随行形变了——所以在拿到真产物之前先做一次穷举预检，别靠上一轮干跑。

#### 实机（0172）：答案落在第一种，而它仍然只证编码

0172 的真环（`logs/sweetlog-0172-0.bin`，`b9837bd1…`，4,198,400 B，148 条 `SWEET CLOCK` 行）跑十旗标链一次 `rc=0`，`verdict.clock_rate` 收在 `samples=1 attempts=2 refusals=0 changed=1 restored=1 skipped=0 stores=4 polls=2 writes=4 rates=1 evidence=proven card_evidence=true unexpected=false`，`decoded=["cc1:0x5"]`。环上九行（行号即文件行号）：

| 行 | 内容 |
| --- | --- |
| 446 | `planID=C2 resource=cc1:0x5 phase=decode result=0 detail=configured sel=0 div=0 div2=0 hz=19200000 raw=0x80000000,0x100000 known=1`——动笔之前先解码一次 |
| 447 | `planID=C5 resource=gcc:0x133014 consumer=sweetclock-rate phase=rate-store result=0 stage=rate-divider write=1 value=0x100003` |
| 448 | `… resource=gcc:0x133010 … stage=rate-update write=2 value=0x80000001` |
| 449 | `planID=C5 resource=cc1:0x5 … phase=rate-set result=0 detail=divider-set hz=9600000 from-hz=19200000 to-hz=9600000 div=0->3 cfg=0x100000->0x100003 cmd=0x80000000 holders=0 stores=2 polls=1` |
| 450 | `… stage=rate-divider write=3 value=0x100000` |
| 451 | `… stage=rate-update write=4 value=0x80000001` |
| 452 | `… phase=rate-restore result=0 detail=divider-set hz=19200000 from-hz=9600000 to-hz=19200000 div=3->0 cfg=0x100003->0x100000 cmd=0x80000000 holders=0 stores=2 polls=1` |
| 453 | `planID=C5 consumer=sweetclock-diag phase=rate-done result=0 detail=rate-changed samples=1 attempts=2 refusals=0 changed=1 restored=1 skipped=0 stores=4 polls=2 writes=4` |
| 454 | `planID=C1 consumer=sweetclock-diag phase=diag-done result=0 detail=votes-applied votes=2 writes=4 withdrawals=2 controllers=4 probes=15 repeats=2 invalidations=1 reattempts=1 rates=1` |

前八行是这一卡自己的行，最后一行是把它记进总账的收尾行。读这九行要注意五件事：

1. **四笔 store 没有夹带**：`write=` 从 1 连到 4，`stores=4` 与收尾行 `writes=4`（所有已登记后端之和）相等——两个数不等就说明有一笔写了没落账、或者落了账没写。
2. **只动了该动的位**：两次 `cmd` 都是 `0x80000000`，`ROOT_OFF` 一直立着；`cfg` 的低五位从 `0x100000` 到 `0x100003` 再回 `0x100000`，`sel`（XO）与 `mode` 一个位没动，两次请求的 `holders=0` 说明没有共享者被判进这一趟。
3. **复原是同一个字，不是"大致回去"**：行 452 的 `cfg=0x100003->0x100000` 与到达值逐字节相同——"停止后修改、复原后等于没动过"这两句需求因此在环上可读。
4. **收尾的词不是 `rate-applied`**：这只 boot 底下还压着 RPMh 的票（同一行 `votes=2`），一整个 boot 只有一句台词，ladder 先认票再认 rate，所以印 `votes-applied`。**"这一趟确实动了编码"的证据是 `rates=1` 这一列，不是那个词**——这也是真环纠正合成环的第一处：合成环先前印 `rate-applied` 而同一行 `votes=2`，两边自洽地错，真环一跑就断言失败。
5. **能力字在环上自证**：行 357 `planID=C1 resource=cc1:0x5 consumer=gcc_pdm2_clk_src … deps=-536870184 depReason=domain-absent enable=-536870184 caps=0x403 parents=3 domain=0x1`——`0x3`→`0x403` 这件事有自己的一行，不读代码也能核。

本趟还多解码了一次：行 446 是同一描述符的第三次走查（起始、列表、本趟），所以 0172 的 `phase=decode` 是 21 行而 0171 是 20 行。审计器按"这只样本被走三趟"逐条对上，再把这一行从 C2 那份按六行表写的计数里减掉，形状检查才继续成立（真环纠正合成环的第二处）。

**它证不到的东西和落地时写的一样窄，没有被这只环改写**：`sel=0` 仍指晶振、root 仍 `ROOT_OFF`、本树没有这一行的 debug mux 编号，所以没有任何下游见过 9.6 MHz；`refusals=0`、`rate-skip` 零行，说明第二种诚实答案（父源频率未知时 `rate-skip detail=origin-rate-unknown` 加 `rates=0 skipped=1`／`detail=zero-writes`）这一趟**没被走到**——样本父源是 XO、表里写着 19.2 MHz，答案是第一种；跳过那条分支只有夹具与审计器覆盖。provider 侧那七条拒绝仍是"代码有、环上没有"，这一环一条都没出现。审计器两种答案都收，但**"跳过"永远只是答案之一，不是这张卡的通过条件**。

### C5-05 配置一个整数模式 RCG

状态：**代码、夹具、审计器与合成环已落地（2026-12-05）；真环待 `ci-0173` 落地后收口。** 一句话结论写在最前面：**这一卡能证的是"名字→选择子"的解析与掩码所有权，不是一次 mux 移动。** 本板上唯一既在该样本的 `gcc_parent_map_0` 里又能被 `gccFixedRate` 定价的父源是晶振，也就是说请求能点名的选择子与到达时字段里那个是同一个数字，所以环上只会读到 `sel=0->0`；GPLL0 的两个选择子（1 与 6）在表里、在本树没有价，等 C5-07／C5-09 给它们定价，第一次真正的 mux 移动才可能出现。

- **目标**：通过一个已知 RCG 在合法固定父源／整数分频配置间切换。
- **前置**：RCG 样本卡、父源已验且被持有；门控与供电／停止凭据具备。
- **需求与边界**：只一个 RCG 变体的整数模式，保留更新握手和必要 safe 配置；不改父 PLL，不加入 M/N/D 分数模式。
- **本地检验**：parent-map、配置掩码、update 顺序／超时；非法 parent 拒绝；请求约束可满足才写。
- **实机检验**：单资源执行一次配置转换，记录 CMD／CFG 与 update 完成，重新解码父源和频率；使用者可恢复运行。
- **预期结果**：一个 RCG 整数模式可用，更新握手有独立证据。
- **失败归属**：C5-05 parent-map／program／update-wait。

#### 父源是一个身份，不是寄存器里的一个背景

C5-04 的请求只有"要多快"，父源由 owner 从到达的字段里读出来、只用来定价——那是"父源是背景"。这一卡把它变成**请求的一部分**：`IOQcomClockRate` 多两个字段，`parentSource` 进时是"要哪个源"（`0`＝`kIOQcomSourceNone`＝不点名、继承到达的那个，即 C5-04 的请求），出时是"实际用的那个"；`fromSel`／`toSel` 是 `SRC_SEL` 的原始字段值，**永远不是身份**。身份与字段值分开存，是因为一行里要能同时读到"我点了谁"和"字段里现在是几"——只有前者就没法验解析，只有后者就没法验请求。

词表只有四个名字：`xo`／`xo-div4`／`gpll0-main`／`gpll0-even`（`clockSources[]`）。`kIOQcomSourceNone` 印 `none`（没有点名），词表之外的源印 `unnamed`（点了本构建没有词的东西）——这两件事不一样，前者是"按到达的走"，后者是调用方的 bug，所以不合并成一个 `unknown`。词表**不决定**某个时钟有没有这个父源：那张表是时钟自己的 `gcc_parent_map_0`，所以一个"词表里有、这个时钟的表里没有"的源必须由 owner 报 `no-such-parent`，否则环上读到的就成了这个驱动的词表而不是硬件的表。

解析两步，两个表各管一件事：`wantSource=wanted?wanted:match->source` 先在**这个时钟自己的** parent 表里按 `source` 找到 `localID`（＝选择子），找不到就是 `no-such-parent`；再做 `gccFixedRate` 定价，定不出来就是 `parent-rate-unknown`。**两个拒绝词不合并**：前者是"请求落在硬件自己的表外"，后者是"表里有这个选择子、本树不知道它的频率"，一个指向硬件、一个指向本树的知识缺口，读环的人必须能分清自己撞的是哪一个（C5-04 里那个同义的 `parent-not-fixed` 已并成后者）。

#### 三个字段的所有权，以及"同字里有位动了"为什么是错误

`owned = SRC_DIV | SRC_SEL<<8 | MODE<<12`，写的是 `newCfg=(cfg&~owned)|div|sel<<8`（`MODE` 写 0：这一卡对本后端不拥有的任何模式没有编码）。读回之后有三道互不覆盖的判断：

| 判断 | 返回 | 什么时候 |
| --- | --- | --- |
| `readback-diverged` | `IOError` | 读回的三个字段不是刚写进去的值——store 没生效，或者同字里 `sel`／`mode` 跟着动了 |
| `stray-bits` | `IOError` | 三个字段读回都对，但 `owned` 之外的位相对写入前变了：这一笔不是它声称的那一笔 |
| `state-changed` | `Busy` | 决定所用的那个字被重读了一遍，两次读之间硬件动过 |

`stray-bits` 是这一卡新增的词，也是"掩码所有权"唯一能被证伪的地方：读-改-写如果漏掉一位，读回就对不上；如果那位由硬件自己动，读回也会对不上。两种都不许进而被抹平成成功。`already-encoded` 的条件也从 C5-04 的 `newDiv==div` 扩成 `newDiv==div && newSel==sel`——同一个频率在新旧两个源上都成立时，"编码已在位"必须指两个字段都在位。

成功行的 `detail` 走 **divider 优先**的阶梯：`(backDiv!=div)?"divider-set":"parent-set"`。先问分频，是因为这一卡唯一能改的就是这两个字段，而"改了两个"也必须读成 `divider-set`（审计器的不变式是 `(detail=='divider-set')==(fromdiv!=todiv)`，反过来的话一行既是 mux 移动又是分频移动就会读成前者）。**`parent-set` 在本树不可达**，代码里照样写它：到达的父源必须可定价这一趟才跑得起来，而只有 XO 既在表里又有价，于是到达选择子与目标选择子同号；夹具也造不出这一例（到达 `sel=1` 就没法定价，`parent-rate-unknown` 会先拒绝）。等 C5-07／C5-09 给 GPLL0 定价，第一个真 mux 移动会落在这条线上，那时它报的是自己移动的选择子而不是一个没动的分频。**这一句必须留在文档里**：`parent-set` 目前是"代码有、环上没有"，不因为代码里写了就当成已验证。

#### 扫描：四个名字，三种答案，零次写

诊断在前向请求之前先做一遍**写-free 的扫描**：按词表顺序，对每个名字以 `state.configuredHz`（这个时钟现在真正编码出的频率）提问。这个请求在结构上不可能写——一个频率的合法编码只有那么几个，而"产生它当前频率的那个编码"就是字段里已有的那个，所以每个探针都停在 `already-encoded`、`stores=0`、`sel=0->0`、`to-hz==from-hz`。答案因此是"这个时钟对每个身份的回答"，不是猜测：

| 名字 | 答案 | 为什么 | 行级 |
| --- | --- | --- | --- |
| `xo` | `already-encoded` | 表里有选择子 0，且有价（19.2 MHz） | `INFO`、`stores=0`、`sel=0->0` |
| `xo-div4` | `no-such-parent` | 有价（4.8 MHz）但 `gcc_parent_map_0` 里没有它的选择子 | `WARN` `-536870201` |
| `gpll0-main` | `parent-rate-unknown` | 表里有选择子 1，本树定不出价 | `WARN` `-536870201` |
| `gpll0-even` | `parent-rate-unknown` | 表里有选择子 6，本树定不出价 | `WARN` `-536870201` |

到达的父源也在扫描里被问一次，这是**正控**：如果它回来的不是 `already-encoded`，那么"请求能不能点名"这件事在这只环上就还没成立，于是请求之前就已经说了，而不是等到一个说不清的失败。计数 `parents=4`／`parent-refusals=3` 单列在收尾行上，**不并进** `attempts`／`refusals`：那两个数是"这一趟声称的那一次配置变更"的账，扫描不是变更。

两个判定点都点名：前向与复原都带 `parentSource=state.selected.source`（这个时钟的 map 真正解析出的那个源）。频率是"源×分频"的属性，不点名就是让 owner 去猜——而 C5-04 正是"猜"，这一卡把猜的部分换成了解析。

#### 行形与行预算

一环一采样：扫描四行、前向两笔 store + 一行、复原两笔 store + 一行、账一行。store 行仍在它自己的请求行**之前**（owner 在 `controller->setClockRate` 内部印），而**扫描四行必须在第一笔 store 之前**——扫描是在请求之前问的，落在两笔 store 之间就意味着有一笔请求写到一半时又问了四次。

| 时刻 | 行 |
| --- | --- |
| 扫描 1 | `… phase=rate-parent result=0 detail=already-encoded from-hz=19200000 to-hz=19200000 div=0 cfg=0x100000->0x100000 cmd=0x80000000 holders=0 stores=0 polls=0 parent=xo sel=0->0` |
| 扫描 2 | `[WARN] … phase=rate-parent result=-536870201 detail=no-such-parent hz=19200000 from-hz=19200000 … parent=xo-div4 sel=0` |
| 扫描 3／4 | `[WARN] … detail=parent-rate-unknown … parent=gpll0-main sel=0`／`parent=gpll0-even sel=0` |
| 前向 | `… phase=rate-set result=0 detail=divider-set from-hz=19200000 to-hz=9600000 div=0->3 cfg=0x100000->0x100003 … stores=2 polls=2 parent=xo sel=0->0` |
| 复原 | `… phase=rate-restore result=0 detail=divider-set from-hz=9600000 to-hz=19200000 div=3->0 cfg=0x100003->0x100000 … parent=xo sel=0->0` |
| 账 | `… phase=rate-done result=0 detail=rate-changed samples=1 attempts=2 refusals=0 changed=1 restored=1 skipped=0 stores=4 polls=4 writes=4 parents=4 parent-refusals=3` |

**成功行不再印 `hz=`**：成功时 `to-hz` 就是它，而失败时（`hz=` 与 `from-hz=` 并列）那个数才是"你要什么"与"你现在是什么"的区别所在——拒绝行保留它。这一条同时是预算决定的：环上每一行是 `[INFO] `／`[WARN] ` 加消息（两个标签同长，7 B），而 `SWEET CLOCK:` 与 `SWEET LOG:` 同长，所以预算 254 B 就是"标签＋消息"。合成环实测（含标签）：四行 `rate-parent` 最长 **248 B**（`parent=gpll0-even` 的 `WARN`，真 0173 环上这一形真的出现了，同值 248）、`rate-restore` **242 B**、`rate-set` **238 B**、账行 **216 B**、`rate-store` **145 B**；真 0172 环的时钟行最长 **238 B**（是 C4 那条 `phase=pair`）。248 到 254 只剩 6 B，而这 6 B 不是"随机余量"——那一行上可增长的三样东西都已取到最坏值：父源名最长两个都是 10 字符、`hz=`／`from-hz=` 各 8 位、`cfg=`／`cmd=` 各 10 字符。**再往这个名字上挂任何一列都会顶穿预算**，这是这一卡把 `hz=` 从成功行拿掉的直接原因。

#### 本地证据

- **代码**：`IOQcomClock.h`（`parentSource`／`fromSel`／`toSel`）、`IOQcomClock.cpp`（词表与 `clockSourceName`、`setClockRateInternal` 保住 `wantedParent` 并在行上追加 `parent=`／`sel=`、`diagnoseRate` 的写-free 扫描与两列账）、`IOQcomGCC.cpp`（`gccRateTable` 从绝对 Hz 改成 num/den 比例：`{1,1,0,"bypass"}`／`{1,2,3,"div2"}`——表若还写着 Hz，就只对一个源成立；分辨率与两道拒绝、掩码三字段、`stray-bits`、divider 优先的 detail 阶梯）。没有新文件、没有新 ABI、写仍只经 GCC 那一个 `writeRegister`。
- **夹具**：C5-04 的十三个用例全部保留，新增六个：点名 `xo` ⇒ `already-encoded`、`stores==0`、`polls==0`、`fromSel==toSel==0`、回来的是**实际用的**那个源；点名 `xo-div4` ⇒ `no-such-parent`（有价、表里没有，证明"哪个表说了算"）；点名 `gpll0-main` ⇒ `parent-rate-unknown`（表里有、定不出价）；点名 `99` ⇒ `no-such-parent`（调用方的 bug 落在同一道拒绝上）；`gccRateStrayBit`（设备模型在 `0x14` 的写里偷偷置 `1<<16`）⇒ `stray-bits`、`stores==2`、`IOError`；端到端那一趟的账要 `… stores=4 polls=4 writes=4 parents=4 parent-refusals=3`。跑 `rc=0`。
- **审计器**：`--c5-05` 人格（隐含 `--c5-04`，同一个 `check_clock_rate`）核的是——四行 `rate-parent` 的名字、顺序等于词表序、每行 `sel==(cfg>>8)&7` 且与旁边的 `cfg` 自洽、成功的探针 `stores==0 polls==0 holders==0`、`to-hz==from-hz` 且 `div`／`cfg`／`sel` 三对各自两两相等（成功行三对都印、拒绝行三对都不印：`looked-at-and-not-moved` 与 `never-mentioned` 是两句不同的话）、`detail` 与名字的对照表（xo⇒`already-encoded`、xo-div4⇒`no-such-parent`、两个 GPLL0⇒`parent-rate-unknown`）、账上 `parents`／`parent-refusals` 等于行数、请求行 `parent=` 必须是被扫描答过的那个、缺 `parents=` 列的旧环由 `require_terminal` 报**原因**（"这只环早于 C5-05"）而不是报一句看不懂的断言。另外把"只读 boot 不许有别的声音"那条门改成放行**这一趟自己判过的拒绝行**（`refusal_rows`），不是给 `rate-` 前缀开口子：扫描故意拒三个，这三行必须被点名放进 `allowed`，第四行出现别的 `rate-` WARN 仍然打红。
- **合成环**：`make-c5-05-ring.py` 十五个变体（一环正样本 + 十四个应当打红的：无扫描、旧环形状、账少一个名字、账上的拒绝数不对、顺序颠倒、一个名字问两次、探针写了、XO 被拒、两个拒绝词互换、GPLL0 上声称 mux 移动、报了没找到的频率、选择子与 `cfg` 不符、请求点名扫描拒过的源、请求行没有 `parent=`），`selftest-c5-05-auditor.py` 输出 `PASS - 15 variants, the verdict fields and 3 scope checks`；范围检查：`--c5-04`／`--c5-03`／`--c5-02` 都拒这只环（它带着它们没放行的行）、`--c5-05` 拒真 0172 并说出**原因**、`--c5-04` 仍把 0172 读成它写的那只环。旧自检 23／43／30／22 仍全绿。
- **打包**：`out-bs/mk16k-0173.sh`（3,041 行）已在本轮产物上跑通，产物是 `artifact-0173/kernel.development.mh2lm`（18,127,072 B，`beb7dd07…`，比 0172 多 120 B）。门是 14 段符号表／149 条（147 个不同名字，重复的两条是刻意重述 `setClockRate` 那一对）与 20 张字面量表／454 条（445 条不重复）；`setClockRate` 两条 mangle 没动，这正是"新字段进了结构体、没进参数表"的反证——它若进了参数表，`$` 锚死的整名比对会当场拒绝这个内核。
- **门是双向的**：拿 0173 的脚本去包 0172 的内核（`3796e869…`），它在这一卡的**第一**条上就拒——`kernel is missing a C5 clock-rate row: … polls=%u parent=%s sel=%u`（0172 没有那两列）；反过来拿**未改动的** 0172 脚本去包 0173 的内核，它同样拒，停在同一张表的成功行上——`kernel is missing a C5-04 row: … detail=%s hz=%llu from-hz=%llu to-hz=%llu …`（0173 已经没有那一形）。两支脚本互拒对方的产物，说明这些门读的是这一轮的形状，不是一份顺手抄来的清单。
- **这一轮门替我们抓到一条真事**：0172 脚本钉的 C5-04"成功行"字面量在 0173 上是**缺席**的——`hz=` 被拿掉、尾部接上 `parent=%s sel=%u->%u`，连前缀都对不上。所以换形不是笔误，是这一卡的产物本身；处理是把成功行、拒绝行、账行三条重钉成新形，并加一条**负向门**：旧成功行的前缀必须已经消失（`grep -qF` 只能证"在"，"不在"只能用退出码证）。一条门在下一轮被自己的产物拒绝，比十条门一路放行更能说明它在看东西。
- **两个钉不住的词，写明不钉**：`xo` 只有两字节，低于 `strings -a` 的四字节下限，永远不会成为单独一行，所以它不在字面量门里——到达源的名字由环上的 `parent=xo` 证（审计器核四行扫描与请求行），而 `xo-div4`／`gpll0-main`／`gpll0-even` 都在门里。`parent-set`／`stray-bits` 是代码有、环上达不到，钉它们钉的是"代码还带着这条路"。把这三句写进脚本注释，是为了不让"门过了"被读成"门看过了"。
- **镜像**：19 张全部产出，主图 `boot-16k-0173-gpioirq-panel-pipeline.img` **35,545,088 B**／`09168d17…`；`dispcc` 那张与主图同 sha（同内核同默认树，本该如此）；固件仍是 `panel-uefi-0121a14-bootargs608/kernel-panel.blob`（`27e7a1d1…`，1,987,136 B）。连跑两次，主图 sha 不变——可重现这件事靠的是脚本里 FAT 时间戳固定那一处，它没被这一卡碰动。
- **0173 真环收口**（`logs/sweetlog-0173-0.bin`，`840ce041…`，4,198,400 B）：十一面旗标链一次 `rc=0`，`samples=1 attempts=2 refusals=0 changed=1 restored=1 skipped=0 stores=4 polls=2 writes=4 parents=4 parent-refusals=3`、`evidence=proven`、`card_evidence=true`、`unexpected=false`、`arrived_parent=xo`、`detail=rate-changed`，与预测逐字相符。四行扫描落在 447～450 行、按词表序：`xo`⇒`already-encoded`（`INFO`，`stores=0 polls=0 sel=0->0`）、`xo-div4`⇒`no-such-parent`、`gpll0-main`／`gpll0-even`⇒`parent-rate-unknown`，三条拒绝都把名字印在行上；请求两行 `parent=xo sel=0->0`，`write=` 1→4 连续，复原 `cfg=0x100003->0x100000` 与到达字逐字节相同。真机 UPDATE 位仍在第一读就清，所以每次请求 `polls=1`、账上 `polls=2`（合成环写 2／4）——这一条也是预测对了。最长一行 **248 B**（`gpll0-even` 那条 `WARN` 探针）：上一段算的最坏值在真机上真的出现了，离 254 只剩 6 B，`fWrite` 收到的是整行。
- **真环打红的是审计器，不是内核**：第一次跑，`RATE_PARENT_ROW` 只匹配上三行，`len(probes)==parents` 当场断言失败——成功探针印的是 `div=0->0`（与 `cfg`、`sel` 一样是一对），正则却要求 `div=%u` 后紧跟空格。而合成环的 `probe_row()` 写的也是单个 `div`：**夹具与读者互相印证，于是两者一起错**，十五个变体全绿也抓不到，只有真产物能。改法三处——正则收下 `div=%u(?:->%u)?`；加一条形状断言（成功行三对必须都在且两两相等，拒绝行三对必须都不印），让"这一形必须存在／必须不存在"在同一处说清；夹具同步印成对，并加第 16 个变体 `parentdiv`（成功行只印单个 `div`，即旧夹具那一形）必须被拒。改完 `PASS - 16 variants, the verdict fields and 3 scope checks`，旧三份 23／43／30／22 仍全绿，真环 `rc=0`。记在这里的原因是它属于这一类：**合成了自己想要的形状再去核，核的只是自己的想象**；能纠正的只有真产物。

#### 这一卡证不到什么

- **没有一次真正的 mux 移动**：唯一的可定价父源就是到达的那个，所以环上是 `sel=0->0`、`stores` 全部来自分频。`parent-set` 是代码有、环上没有。
- **没有频率**：root 仍 `ROOT_OFF`、本树没有这一行的 debug mux 编号，两条路和 C5-04 一样都关着；`to-hz` 仍是读回字段自己算出来的。
- **句柄侧的门一条都走不到**：诊断不带 consumer 句柄，同 C5-04；`provider` 那七条仍是代码有、环上没有。
- **GPLL0 的价格**：等 C5-07／C5-09。在那之前 `parent-rate-unknown` 是本树对 GPLL0 的诚实答案，不是缺陷。
- **"使用者可恢复运行"**：本卡做不到，因为从来没有任何使用者指着这个样本跑过（没有 `enableClock` 实现、也没有这条 debug mux）。这一条要等 C6 之后真正有消费者时才有落地处。

### C5-06 为同类 RCG 增加分数模式

状态：**0174 实机收口（2026-12-05）。** 一句话结论写在最前面：**这一卡证的是"分数请求被拒的理由是准的"，不是"分数频率配起来了"。本树没有一个带分母的 RCG，所以 M/N/D 一个字都没有写。**

- **目标**：正确配置一个已证合法的 M/N/D 分数频率。
- **前置**：C5-05；该分数模式和位宽已核实，安全样本供电满足要求。
- **需求与边界**：只该 RCG 类型的一组分数配置；不同时增加另一 RCG 变体或 PLL 改频。
- **本地检验**：M/N/D 编码、符号／反码和整数计算溢出、模式转换及 update 失败；独立参考计算频率。
- **实机检验**：实际字段／模式与指定合法配置一致，update 完成且样本运行；可用计量手段单独验证实际频率。
- **预期结果**：分数模式独立于整数模式验收，不能靠整数样本通过代替。

#### 前置不成立：本树上每一个 RCG 的 `mnd_width` 都是 0

卡片的前置是"该分数模式和位宽已核实"。核实的结果是它不成立，而且不是"还没查到"，是三处证据都指向同一个数字：

| 出处 | 行 | 说的是什么 |
| --- | --- | --- |
| vendor 的 DT 描述 | `02-gcc.md:105`、`05-rate-and-power.md:265` | `gcc_pdm2_clk_src` 的 `mnd_width = 0`，只有 `hid_width = 5` |
| 本树声明的 DISPCC 那个 RCG | `IOQcomDispCC.h:125` | `disp_cc_mdss_mdp_clk_src` 同样 `mnd_width = 0` |
| vendor 的 `ftbl_gcc_pdm2_clk_src` | 同上 | 只有两行：19.2 MHz（div 1）、9.6 MHz（div 2），没有一行是分数 |

也就是说：**本树声明的每一个 RCG 都没有分数计数器**，vendor 的频率表里也没有任何一个"分母不是 1"的合法频率。要做到卡片要求的"正确配置一个已证合法的分数频率"，得先有一套 M/N/D 的位域布局（哪几位是 m、哪几位是 n、D 在哪、符号怎么取、是否反码），而这一份布局树里没有：没有 vendor 的编码器可抄，也没有任何声明可依。凭空写一组 m/n 字就是本项目明令禁止的**猜参数表**，而且是猜在写路径上——比猜在只读路径上更坏。

所以这一卡照 C5-03 的形状收口：**本板上没有可配的对象，就诚实地说"没有"，并把"没有"说准。** 具体做法是把"这个请求为什么被拒"从一句 `rate-unsupported` 拆成四个有名字的答案，每个答案指向不同的仪表，读环的人能分清自己撞的是"算法"、"分频字段"还是"这一类型根本没有计数器"。

#### 三个问题，一句一句都是 vendor 自己的代数

新增三个纯算术帮手（都在 `IOQcomGCC.cpp`，不碰寄存器、只在拒绝路径上跑）：

- `gccRatio(parentHz, hz, &num, &den)`：把"要的频率 ÷ 父源频率"折成既约的 num/den，分母是父源。折不进两个 32 位（分子或分母超过 `0xffffffff`）就返回 false——一个计数器只有两个 32 位字，装不下就谈不上编码。
- `gccDividerEncoding(num, den, &div)`：**分频字段自己的规则**。这个字段是 vendor 的 `2/(d+1)`（`d=0` 是旁路 `1/1`），所以一个比例是它的business，当且仅当 `2*den/num` 是整数、在 `[2, 32]` 里——即 `plusOne = 2*den/num`、`plusOne-1 <= kGccCfgSrcDivMask`。`num==den` ⇒ `div=0`。这不是新知识，是 C5-04 那条派生公式反过来解。
- `mndWidth`：`GccClock` 多一个字段，七行全填 `0`。填的不是"默认值"，填的是 vendor 对每一个 rate generator 的声明；一个在这里填了非零宽度的行，同时也就声明了"这一行有一套已核实的 M/N/D 布局"，本树没有这样的行。

`!legal` 之后的阶梯因此是四句，**顺序本身就是论断**：

| 顺序 | 条件 | `detail` | 为什么在这一格 |
| --- | --- | --- | --- |
| 1 | `hz == 0` | `rate-unsupported` | 零不是任何编码能产生的频率，问它"哪种分数"没有意义 |
| 2 | 折不进两个 32 位 | `ratio-overflow` | 分子已经溢出，下面任何关于分数的判断都建立在错的数上 |
| 3 | 分频字段能拼出这个比例 | `rate-unsupported` | 这不是"类型没有计数器"，是**表没列这个频率**——两句话指向两个不同的修法 |
| 4 | 类型没有计数位宽 | `mnd-width-zero` | 到这里才能说"这台机器缺的是那个仪表" |
| （5） | 有宽度但本树没有布局 | `mnd-encoding-absent` | **本树不可达**，留位并写明"计划可能、尚未写"，而不是"频率不可能" |

第 3 步在第 4 步之前不是排版问题，是这一卡唯一能自证的地方：**先把便宜的解释排除掉，最后那句关于硬件的断言才成立。** 12.8 MHz 就是证明这一点的样本（下一节）。

#### 12.8 MHz：字段到得了，表没列

`12.8 MHz = 19.2 MHz × 2/3`，既约比例 2/3，`plusOne = 2*3/2 = 3` ⇒ `div = 2`，在 `0x1f` 里。也就是说**这个分频字段拼得出 12.8 MHz**，写 `cfg` 的第 `SRC_DIV` 位就是它。但 vendor 的频率表 `ftbl_gcc_pdm2_clk_src` 里没有这一行，vendor 也没说 PDM 该跑 12.8 MHz。所以：

- 这一卡**不往 `gccRateTable` 加 12.8 MHz**。加一行就是拿"字段到得了"当"这个频率合法"，而这张表的许可是 vendor 给的，不是算术给的——**字段的射程不是表的许可**。
- 审计器专门有一个变体 `fractionword`：把 12.8 MHz 那个请求的 `detail` 写成 `mnd-width-zero` 就必须打红。因为对 12.8 MHz 说"这一类型没有分数计数器"是**假话**：这一类型的限制不在这里，在表里。一个把两句真话合成一句的实现在这一格上就会露出来。
- 这一条记成 finding：将来若有人要给 PDM 跑 12.8 MHz，缺的是 vendor 对该频率的许可（或一条独立的合法性论证），不是分频编码——编码已经有了。

#### 巡检里多一次请求，账上多两列

`diagnoseRate` 每个样本在**正向／复原这一对之前**多发一次分数请求：`(configuredHz*3)/5`，即 19.2 MHz 的 3/5 ＝ 11.52 MHz，`parentSource` 仍点名这个时钟自己的源（频率是"源 × 比例"的属性，不点名就是让 owner 去猜）。放"之前"是有意的：**一个真能写 M/N/D 的类型会在这里落一笔 store，那笔 store 会把后面正向请求读到的 `from-hz` 改掉**，于是污染会以"两行的 `from-hz` 对不上"的形式出现在环上，而不是被掩盖。变体 `fractionorder` 就是查这个的（把分数行挪到对之后必须打红）。

3/5 是故意选的：它既不是表里的频率、也不是表里频率的整数倍，一个按整周期计数的分频器拼不出它（`2*5/3` 不是整数），所以它的答案必然落在第 4 格。同时它也不是"随便一个怪数"——它是"这个样本现在频率的 3/5"，一个真要配分数模式的调用方会真的这么问。

账上新增两列，与 C5-05 的 `parents`／`parent-refusals` 同理**不并进** `attempts`／`refusals`：

- `fractional`：这一趟发了几次分数请求（一环一采样 ⇒ 现在是 1）。
- `fractional-refusals`：其中被拒了几次。`fractional == fractional-refusals` 正是"这一类型没有计数器"的形状，也是**本板唯一可能的形状**；两个数不相等就意味着有人声称配起了一个分数频率，那是这一卡最该惊动的事。

#### 行形与行预算

一环一采样现在是：四行扫描（C5-05）＋一行分数拒绝（本卡）＋前向两笔 store 与一行＋复原两笔 store 与一行＋账一行。

| 时刻 | 行（`cc1:0x5`，`consumer=sweetclock-diag`） |
| --- | --- |
| 分数请求 | `[WARN] … phase=rate-fraction result=-536870201 detail=mnd-width-zero hz=11520000 from-hz=19200000 div=0 cfg=0x100000 cmd=0x80000000 holders=0 stores=0 polls=0 parent=xo sel=0` |
| 账 | `… phase=rate-done … parents=4 parent-refusals=3 fractional=1 fractional-refusals=1` |

行级不是选的，是推出来的：`IOQcomClock.cpp:1677` 在 `result != kIOReturnSuccess` 时印 `SWEET_LOG_WARN`、`:1691` 在成功时印 `SWEET_LOG_INFO`，而分数请求在这一条上必然失败 ⇒ 它必是 `[WARN]`。它也必然在 `cmd`／`cfg` 两个现场字**读完之后**（阶梯长在读字之后），所以一行真的 `mnd-width-zero` 会带着到达时的 `from-hz=19200000 div=0 cfg=0x100000 cmd=0x80000000 parent=xo sel=0 stores=0 polls=0`——**拒绝行不带 `to-` 也不带 `hz=` 以外的目标**，`hz=` 在这里是"你要什么"。

实测（含 7 B 的 `[WARN] `）：`rate-fraction` **237 B**，比 `rate-parent` 的最坏值 248 少 11 B；账行从 216 B 长到 **251 B**，离 254 只剩 **3 B**。这一条要写在文档里而不是留给人算：**下一个往账行上加列、或让某个计数进两位数的卡片，必须先腾出地方**，否则 `fwrite` 收到的是半行。

#### 本地证据

- **代码**：`IOQcomGCC.cpp`（`GccClock::mndWidth` 与七行填 0、`gccGcd`／`gccRatio`／`gccDividerEncoding`、四级阶梯、`gccRateTable` 注释里记下 12.8 MHz 这条 finding）、`IOQcomGCC.h`（`setClockRate` 的注释写明三个词与"M/N/D 区一字节不动"）、`IOQcomClock.cpp`（分数请求与两列账）。没有新文件、没有新 ABI、写仍只经 GCC 那一个 `writeRegister`；`setClockRate` 的参数表一个字没动（新字段进了结构体、没进参数表）。
- **夹具**：`tools/tests/test-mh2lm-gcc-backend.py` 新增六个请求，逐个与**从 vendor 规则独立算出来的**参考答案比对（不是与阶梯比对），落点是：11.52 MHz（3/5）⇒`mnd-width-zero`、12 MHz（5/8）⇒`mnd-width-zero`、12.8 MHz（2/3）⇒`rate-unsupported`、38.4 MHz（2/1，`plusOne=1`，字段只能除不能乘）⇒`rate-unsupported`、`0`⇒`rate-unsupported`、`19200000ull<<33`（分子超 32 位）⇒`ratio-overflow`；参考答案自己也断言**2/3 与 3/5 必须落在不同的格子里**——一条关于"哪个仪表缺"的阶梯只在能区分这两者时才成立。另有一例是原有的：9 MHz（15/32，`2*32/15` 不是整数）从`rate-unsupported` 改报 `mnd-width-zero`，理由是现在这一句能说得更准。C5-04／C5-05 的用例全部保留，端到端那一趟的账要 `… fractional=1 fractional-refusals=1`。
- **夹具同时被改成"跑在真机的字上"**：巡检那一趟的寄存器里播进 0173 环记录的这一对（`cmd=0x80000000`、`cfg=0x100000`），于是夹具打出来的 `rate-fraction` 行与真机同字（只有 `result=` 不同——夹具的 IOReturn 是自己的小整数）。这一条不是装饰：合成环的行形如果只在"全零寄存器"上核过，核的是夹具的想象。
- **审计器**：`--c5-06`（隐含 `--c5-05`，同一个 `check_clock_rate`）核——`rate-fraction` 行恰好 `samples` 行、必为 `WARN`、`result != 0`、`detail` 在三个拒绝词里、`stores==0`／`holders==0`、`hz == from-hz*3//5`、`from-hz`／`div`／`cfg`／`parent`／`sel` 五个字段与紧邻的那对请求行同值、`detail` 与用**第三份实现**（Python 按 vendor 规则重算的 `fraction_word()`）算出的词相同；账上 `fractional`／`fractional-refusals` 与行数／拒绝数相等，两列缺失的旧环由 `require_terminal` 报**原因**（"这只环早于 C5-06"），而不是报一句看不懂的断言。`--c5-05` 拿着 0174 这样一只环去读必须拒（"它的账上带着分数两列，说明它问了前一张卡没问过的频率"），`--c5-06` 拿真 0173 必须拒（"早于这一卡"），而 `--c5-05` 仍收 0173。
- **合成环**：`make-c5-06-ring.py`（一环正样本＋十三个应当打红的变体：没有分数行、分数行裸着没有两列、分数请求成功、分数请求写了、行级印成 `INFO`、挪到对之后、`hz` 不对、父源不对、`div` 不对、`sel` 不对、`detail` 说成 `rate-unsupported`、两列与行数不符、拒绝数不等于行数），`selftest-c5-06-auditor.py` 输出 `PASS - 14 variants, the verdict fields, the product row and 4 scope checks`；C5-05 的 16 变体自检仍绿。
- **一条真产物比对**：自检里加了一道**不看自己**的检查——把夹具编译出来的那行 `rate-fraction` 与合成环上的那行逐字节比（只豁免 `result=`：夹具的 IOReturn 是自己的小整数；也豁免 `[WARN] `：级别字是串口后端加的，夹具没有那个后端）。它证明过自己有鉴别力：把"3/5"这一个假设同时改错在造环器与审计器里（两边一起改成 5/8 ＝ 12 MHz），**十四个变体全绿**，只有这条比对当场打红。这正是上一卡 `parentdiv` 那个坑的同型，所以这一次把它变成了一条常设检查。
- **打包**：`out-bs/mk16k-0174.sh` 只钉 `mnd-width-zero` 一条（理由见下一节末尾的实测：另外三个词在产物里连字面量都不在）——四个词里只有它在真环上可达；`mnd-encoding-absent` / `ratio-overflow` 是"代码有、环上没有"，钉它们钉的是**编译期恒假的分支**。

#### 0174 真环收口

- **环**：`logs/sweetlog-0174-0.bin`（`60aea3e8…`，4,198,400 B，头 `total=337967`／`flush_sequence=8`／环 4 MiB 未回卷，4,040 行、`nul=0`／`replacement=0`）。**镜像**：`boot-16k-0174-gpioirq-panel-pipeline.img`（`8ee0547e…`，35,545,088 B；ADT `081f63dc…` 与 0173 同一个 ⇒ 设备树没动，环上的差异只可能来自内核；固件 `27e7a1d1…`）。**内核** 18,127,072 B／`1e3e9845…`，与 CI 构建树里 `SHA256SUMS` 相符，且构建树里本卡动过的四份源码与仓库 HEAD 逐字节相同 ⇒ 这只环说的是这一轮的代码。
- **一次 `rc=0`**：十一面旗标链 `--c2-03 --allow-baseline-drift --c4-01 --c4-04 --c4-05 --c4-06 --c3-08 --c4-07 --c4-08 --c4-09 --c5-06`（0173 那条把最后一旗换成 `--c5-05`，其余十个字都一样）。`clock_error=0`、`error_inventory` 空、`clock_warn=10`＝5 条基线漂移＋4 条扫描拒绝＋本卡那一条；`clock_rate` 判决 `fractional=1 fractional-refusals=1 detail=rate-changed evidence=proven card_evidence=true unexpected=false`。
- **分数行落在第 451 行，在正向两笔 store（452／453）之前**：`[WARN] SWEET CLOCK: planID=C5 resource=cc1:0x5 consumer=sweetclock-diag phase=rate-fraction result=-536870201 detail=mnd-width-zero hz=11520000 from-hz=19200000 div=0 cfg=0x100000 cmd=0x80000000 holders=0 stores=0 polls=0 parent=xo sel=0`，**237 B**——与交环之前写进本节的那一行**逐字相同**：`hz`＝19.2×3/5、`from-hz`／`div`／`cfg`／`cmd`／`parent`／`sel` 六个字段与紧邻的那对请求行同值、`stores=0 polls=0 holders=0`、级别字是 `WARN`（因为 `result != success`）。
- **账行第 458 行 251 B，是全环最长的一行**（`console_rows.longest=251`，预算 254 ⇒ **只剩 3 B**）：`… samples=1 attempts=2 refusals=0 changed=1 restored=1 skipped=0 stores=4 polls=2 writes=4 parents=4 parent-refusals=3 fractional=1 fractional-refusals=1`。前七个计数与 0173 **逐字相同**（分数请求被拒得干净：不多一笔 store、不多一次轮询），`write=` 仍 1→4 连续，前向 `div=0->3`／复原 `3->0`、`cfg` 又回到到达时的 `0x100000`。
- **人格双向不兜底在真环上成立**（三条都实测过）：0174 这只环交十一面链但去掉 `--c5-06`（即 0173 那条）⇒ `rc=1`，理由点名"its rate tally carries the fractional counters, so the pass asked for a rate the previous card never asked for"；真 0173 环交 `--c5-06` ⇒ `rc=1`，理由是"this ring predates C5-06 - its rate tally carries no fractional= column"；`--c5-05` 仍收 0173（`rc=0`）。
- **打包**：`out-bs/mk16k-0174.sh` 19 张镜像同一尺寸 35,545,088 B，主图 `8ee0547e…` 与 `…-dispcc` 同 sha（同内核、同默认树，本该如此），**连跑两趟 19 张全部逐字节相同**；门里除了 `rate-fraction`／`mnd-width-zero` 两条字面量，还加了一条**负向门**（旧账行以 `parent-refusals=%u$` 收尾这件事必须已经消失——"不在"只能用 `grep` 的退出码证，`grep -qF` 只能证"在"）；从烧的那张镜像里把内核整段取回来与 `artifact-0174/kernel.development.mh2lm` 相等（在 `0x201a00`）——这一条是站在产物外面看的，脚本自己做的是 ramdisk 回读 `cmp`。
- **打包门在这一轮量到一件比预期更强的事**：`mnd-encoding-absent` 在 `strings -a` 里 **0 次**。`gccClocks[]` 是 const 表、七行 `mndWidth` 全 0，编译器把 `entry->mndWidth != 0` 折成假，连那个词带那条分支一起删了。于是"第 5 格本树不可达"这句不再是文档里的推理，而是产物里的测量——**要是按原计划把它也钉进打包门，这一轮正确的内核会被自己的门拒掉**。同理 `gccRatio`／`gccGcd`／`gccDividerEncoding` 在 `llvm-nm-19` 里 0 命中（三个帮手全部内联），"这一卡没有新入口点、`setClockRate` 参数表一个字没动"也是量出来的，不是读代码读出来的。

#### 这一卡证不到什么

- **没有一次分数配置**：本板上没有一个带分母的 RCG，所以"M/N/D 写下去、模式切过去、更新握手收尾"这三件事一件都没发生。要落地得先有 vendor 的 M/N/D 布局，或者换一个有 `mnd_width != 0` 的 RCG 类型。
- **没有频率**：和 C5-04／C5-05 一样，root 仍 `ROOT_OFF`、没有这一行的 debug mux 编号，`to-hz` 仍是读回字段自己算的；这一卡连"读回字段"都没有，因为它一笔都没写。
- **UPDATE 握手在分数路径上没被验过**：`update-timeout` 只在整数路径上有证据（C5-04 的 512 次预算）。分数路径连 store 都没有，谈 update 是空话。
- **符号／反码**：卡片要求验"符号／反码和整数计算溢出"。`ratio-overflow` 只验了"折不进 32 位"这一半——它是 C 的无符号整数溢出，不是反码。有符号/反码那一半属于一个不存在的寄存器布局，本树无从验起，所以**不声称验过**。

### C5-07 启动一个已配置但未运行的 PLL

状态：**0175 实机收口（2026-12-06）——首次实机采回 `disp_cc_pll1` 启动到达六字（`mode=0 l=0 cal=0 a=0 op=0 usr=0x1`：未配置且仍在复位态），启动门在 `users-present class=SweetMDSS` 零写入干净拦截；真机上既无所有权交接也无“已配置但未运行”的冷态样本，三笔 Trion 启动写由主机夹具＋8/8 变异检验覆盖，待 C6-08 交接后按新环重判。**

- **目标**：按一种 PLL 变体的既定配置启动并建立输出。
- **前置**：PLL 样本卡、真实供电及访问条件成立；PLL 原本停止且无未知使用者。
- **需求与边界**：只一种 PLL、一个已验证配置；不修改 L／alpha 等频率参数，不接管 live／FSM 状态。
- **本地检验**：mode／opmode／lock／output 顺序、各等待超时，部分启动不能被记为已关闭或可释放。
- **实机检验**：从已确认停止态进入 lock 和允许输出态，记录实际完成条件；其下游用已验路径验证可运行。lock 不单独证明输出频率准确。
- **预期结果**：该 PLL 既定配置的主动启动成立。
- **失败归属**：C5-07 admission／start／lock／output。

#### 样本、边界与本板预期（0175 落地）

- **唯一符合条件的变体与样本**：全芯片 GCC 的 `gpll0`／`gpll7`／`gpll9` 均为 `clk_trion_fixed_pll_ops`（FSM／投票模式，且不在 GCC 已映射的四页窗口内），VIDEOCC／CAMCC／GPUCC／NPUCC 尚未初始化（C7／C9 暂缓）。唯一落在已映射窗口内（DISPCC `0x0af00000/0x20000`）的非 FSM 变体是 **Trion PLL**：`disp_cc_pll0`（`0x0000`）开机已由 ABL 继承运行（0174 `inherited-mask=0x1`），唯有 **`disp_cc_pll1`**（`cc2:0x4`，偏移 `0x1000`，SM8150-v2 既定 600 MHz 配置 `L=0x1f`、`CAL_L=0x44`、`ALPHA=0x4000`）在诊断窗口到来时处于停止态（0174 第 2335 行 `SweetMDSS` 才配置并启动它）。
- **单写者与供电边界**：`C0-02` 明确 `DISPCC PLL0/PLL1` 的现役 writer 仍是 `SweetMDSSCore.inc`（写交接点在 C6-08），且诊断跑起来时 `SweetMDSS` 已在注册表存活、XNU 侧 `vdd_mm` 尚未投到 SVS_L1／Turbo；同时本板此前从未在 `SweetMDSS` 写入前观测过 `disp_cc_pll1` 的启动到达字。因此本卡分成两层：
  1. **只读观测（`pll-query`）**：在访问时钟 `cc1:0x1`（`GCC_DISP_AHB_CLK`）现场重读门下，经 `IOQcomDispCC::readRegister` 读出 `MODE`／`L`／`CAL_L`／`USER_CTL`／`OPMODE`／`ALPHA` 六个到达字，按 vendor `alpha_pll_calc_rate`（16 位分数 alpha）重算 `hz`，由 provider 裁定 `verdict`（`stopped`/`running`/`fsm`/`partial`/`unknown`/`unreadable`），零写入；0175 实机环将首次记录 `disp_cc_pll1` 的真实启动到达态。
  2. **启动门与 Trion 引擎（`pll-start`）**：provider 的 `admitPllStart` 先查活着的竞争所有者 `userClass="SweetMDSS"`（`users-present class=SweetMDSS`、`kIOReturnBusy`、`stores=0 polls=0`），随后才是能力位 `kIOQcomPllCapStart`、供电域 `CX`、`owned`、访问时钟现场重读。过门后 `IOQcomDispCC::startPll` 执行完整 Trion 启动链（不写 `L`/`CAL_L`/`ALPHA`/`CONFIG_CTL`）：先拒 `partial-start-latched`／`fsm-controlled`／`already-running`／`partial-state`／`in-reset`／`not-configured`／`config-mismatch`（零写入），随后按 `stage=start`（写 `OPMODE=1`）→ `stage=lock`（100×1 µs 轮询 `MODE.LOCK_DET`）→ `stage=output`（置 `USER_CTL` 位 2:0 并回读校验，再置 `MODE.OUTCTRL` 并回读校验 `LOCK_DET|RESET_N|OUTCTRL` 且无 FSM）执行三笔 store。`OPMODE=1` 落地后任何失败或超时**不回滚**并锁存 `fPllPartial=true`，使后续 `copyPllState` 永远报 `verdict=partial` 而非 `stopped`，后续 `startPll` 直接以 `partial-start-latched` 拒绝。
- **行预算**：新增独立 `diagnosePlls` 通道（排在 `diagnoseRate` 之后、`diag-done` 之前），不往已 251/254 B 的 `rate-done` 行追加任何列；全部 6 条 `phase=pll-*` 实编产物行最长 185 B（全字 `0xffffffff` 最坏仍 ≤ 241 B），`diag-done` 保持 215 B 不变。
- **本地证据**：
  - 源码：`IOQcomClock.h/.cpp`、`IOQcomDispCC.h/.cpp`（无新文件、无新 ADT 属性、无新 MMIO 窗口，写仍只经 `IOQcomDispCC::writeRegister`，`test-mh2lm-clock-pll.py` 源码断言禁止对 `L`/`CAL_L`/`ALPHA` 调用 `writeRegister`）；
  - 主机夹具：`tools/tests/test-mh2lm-clock-pll.py` 七段（默认拒绝与句柄计数、provider 门序与活 `SweetMDSS` 拦截、DISPCC 六种写入前拒绝、三笔 store 顺序与 `USER_CTL` 高位保留及 3 次锁轮询验证、100 次锁超时不回滚＋`fPllPartial` 锁存、`USER_CTL`/`MODE` 回读失败锁存、实板形 `diagnosePlls` 与 254 B 预算）在 ASan/UBSan 下 PASS；既有四套时钟测试（`clock-provider`/`dispcc-backend`/`clock-domain`/`gcc-backend`）全绿；
  - 变异检验：8 处独立变异（跳过 `users-present`、`fsm-controlled`、`already-running`、`in-reset`、`config-mismatch`、锁超时回滚 `OPMODE`、锁超时不锁存 `fPllPartial`、覆盖 `USER_CTL` 高位）8/8 全部当场打红；
  - ARM64 单编：以 0174 构建树真实 XNU 头文件在 `iokit/DEVELOPMENT` 下用 `clang++-19 -target arm64-apple-darwin` 编过 `IOQcomClock.cpp`、`IOQcomDispCC.cpp`、`IOQcomGCC.cpp`、`IOQcomRPMhCC.cpp`，四文件全部 `rc=0`、无新增告警类别；
  - 审计器与自检：`audit-clock-log.py --c5-07`（蕴含 `--c5-06`）＋`make-c5-07-ring.py`＋`selftest-c5-07-auditor.py` 输出 `PASS - 16 variants, verdict fields, 6 product rows and 3 scope checks`（含 6 条实编产物行与合成环逐字比对，以及与 `IOReturn.h` 码表核对；`--c5-06` 拒 C5-07 环、`--c5-07` 拒真 0174 环并报 `predates C5-07`、`--c5-06` 仍收真 0174），既有 `c5-03`～`c5-06` 自检全绿。
  - CircleCI 标记：`.github/workflows/circleci.yml` 新增 3 条 `require_marker`（均已本地核对匹配）。
- **0175 真环收口（2026-12-06）**：
  - **产物与源码**：内核 `kernel.development.mh2lm` 18,130,544 B / `395d5e9c…`（与包内 `SHA256SUMS` 一致），构建树四份源码（`IOQcomClock.{h,cpp}`、`IOQcomDispCC.{h,cpp}`）与仓库 `a0a43a7` 逐字节相同；打包 `out-bs/mk16k-0175.sh` 钉入 19 个 C5-07 符号与 14 条字面量（拿 0174 内核负向测试当场报缺 `__ZN21IOQcomClockController10copyPllIDsEPjj`），19 张镜像两趟逐字节一致，主图 `boot-16k-0175-gpioirq-panel-pipeline.img` 35,545,088 B / `0e753cf4…`（与 `…-dispcc.img` 同 SHA；ADT `8d69b945…` 与固件 `27e7a1d1…` 不变），FAT 抽回 `kernel.macho` 逐字节一致。
  - **真环审计**：`logs/sweetlog-0175-0.bin`（`dde6acba…`，4,198,400 B，`total=344105` / `flush_sequence=9` / 未回卷，4,090 行），正常进桌面、亮屏与触摸正常；跑十二旗标链（含 `--c5-07`）一次 `rc=0`（报告存档 `scratch/artifact-0128/device-log-review-0175-c5-07.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=12`（较 0174 净增 C5-07 两条预期拒绝）、`clock_lines_total=160`（净增 7 行：`pll-publish:1`/`pll-bind:2`/`pll-query:1`/`pll-start:1`/`pll-done:1`/活门 `decode:1`），`console_rows.longest=251/254` 未增长。
  - **实测六行与硬件新发现**：
    - 第 194 行 `phase=pll-publish result=0 kind=trion offset=0x1000 caps=0x101 supply=0x1 access=cc1:0x1 owned=1 writes=0`
    - 第 460 行 `phase=pll-bind result=0 generation=2 kind=trion offset=0x1000 access=cc1:0x1 supply=cx caps=0x101 owned=1 reads=0`
    - 第 461 行 `planID=C2 resource=cc1:0x1 phase=decode result=0 ... enable=1 off=1 raw=0x80000003`（活门实时重读）
    - 第 462 行 **`phase=pll-query result=0 verdict=stopped mode=0 l=0 cal=0 a=0 op=0 usr=0x1 hz=0 cfg=0 run=0 fsm=0 reads=13`**——首次实机证清 `disp_cc_pll1` 开机到达时不仅处于停止态，而且 **ABL 从未配置过它（`mode=0` 仍在复位态、`l=0`/`cal=0`/`a=0` 全零、`USER_CTL` 硬件复位初值自带 bit0 `0x1`）**。因此即使没有 `SweetMDSS` 活实例挡门，C5-07（禁止写 `L`/`alpha`）也必然在 `in-reset`/`not-configured` 拒绝，本板开机窗口在硬件事实上就不存在“已配置但未运行”的 PLL。
    - 第 463 行 `[WARN] ... phase=pll-start result=-536870187 stage=admission detail=users-present class=SweetMDSS stores=0 polls=0`（`evidence=refused`、`card_evidence=true`、`unexpected=false`）
    - 第 464 行 `[WARN] ... resource=cc1:0x1 ... phase=pll-bind result=-536870160 detail=pll-not-published reads=0`
    - 第 465 行 `phase=pll-done result=0 detail=start-refused plls=1 queries=1 refusals=1 attempts=1 started=0 start-refusals=1 partial=0 writes=0`
    - 随后第 2314～2329 行 `SweetMDSS` 正常完成 `disp_cc_pll1` 配置与启动（`PLL0=1380MHz PLL1=600MHz inherited-mask=0x1 AHB=75MHz MDP=460MHz cold=0`），零干扰。
  - **双向不兜底实测成立**：0175 环交 `--c5-06`（去掉 `--c5-07`）`rc=1` 并点名两条新增 `pll-start`/`pll-bind` WARN；0174 环交 `--c5-07` `rc=1` 报 `this ring predates C5-07`；`--c5-06` 仍收 0174（`rc=0`）。
  - **本卡证不到什么**：真机未执行 `OPMODE=1`→`LOCK_DET`→`USER_CTL`→`MODE.OUTCTRL` 三笔启动写（目前仅主机夹具＋8/8 变异覆盖），也未验证下游运行或输出频率；真机启动实证需待 C6-08 完成 `SweetMDSS` PLL 所有权交接并由前置配置将 PLL 置于已配置停止态后重判。

### C5-08 停止自己拥有且无使用者的 PLL

- **目标**：在全部下游释放后关闭一个已由 C5-07 启动的 PLL。
- **前置**：C5-07；全部子源、门控及其他 master 的所有权明确。
- **需求与边界**：只该 PLL 的停止；下游仍选择或仍运行时拒绝，不借机重配共享 GPLL。
- **本地检验**：子引用／未知 owner 拒绝、停止顺序及期限、超时后保持不确定账本。
- **实机检验**：取得下游退出证据后执行 stop，确认该类型输出／运行条件消失；再用 C5-07 恢复。
- **预期结果**：该 PLL 的启停可闭合，未支持共享运行中改频。
- **失败归属**：C5-08 children／disable-output／stop-wait。

### C5-09 离线修改一个 PLL 的频率配置

- **目标**：在 PLL 停止时配置第二个已核实的合法频率。
- **前置**：C5-07／08；新频率参数及电源要求已确认并满足。
- **需求与边界**：只同一种 PLL 的离线配置；使用已验启停；不改变 live PLL，不猜参数表。
- **本地检验**：参数表、L／alpha 等字段边界、频率计算、配置失败保留状态；旧配置不会被当成新频率成功。
- **实机检验**：stop→配置字段→start／lock→下游运行，记录实际字段重算结果；无独立计量时只验配置／锁定合同。
- **预期结果**：一个新离线频点可用；live retune capability 继续关闭。
- **失败归属**：C5-09 rate-table／program／new-config-check；启停既有错误保留对应 phase。

### C5-10 拒绝不相容的共享频率约束

- **目标**：两个使用者提出不相容约束时，在改硬件前给出确定拒绝。
- **前置**：C1-05 公共账本合同本地通过、一个已验 setRate 后端；不要求先取得普通 GCC gate 的实机样本。
- **需求与边界**：定义并实现 min／max／exact 的一个公共仲裁合同；本卡只新增冲突处理，合法单消费者配置仍走已验实现。共享 parent 的隐式改频未经授权时同样拒绝。
- **本地检验**：可满足区间、冲突 exact、上下限冲突、撤回后重新可满足；拒绝保持旧票／旧配置。
- **实机检验**：两个诊断消费者发冲突请求，第二个无任何硬件写且原时钟继续；撤回冲突方后合法请求可完成。
- **预期结果**：共享 setRate 不采用最后写入者覆盖策略。
- **失败归属**：C5-10 constraints／arbitration／no-write-rejection。

#### 实现与实机收口（0176 真环通过）

- **公开仲裁契约**：在 `IOQcomClock.h/.cpp` 新增 `IOQcomRateConstraintMode`（`Range`／`Exact`）、`IOQcomRateConstraint`（`minHz`／`maxHz`／`parentSource`／`allowParentChange`）、`IOQcomRateArbitration` 与 `IOQcomClockProvider::{requestRateConstraint, releaseRateConstraint, inspectRateConstraints}`，采用固定容量 `fRateEntries[8]` × `kIOQcomRateHolders=4` 表（仅在 `fLock` 下修改，不跨后端虚调用持锁；`withdrawController` 与 `stop` 同步清空对应控制器的约束表）。
- **零写入拒绝与共享父时钟保护**：
  1. 参数与门控阶段（`stage=constraints`）：在接触硬件前校验区间合法性（`minHz>0`、`minHz<=maxHz`、Exact 必 `min==max`）、控制器与描述符、`kIOQcomCapSetRate`、`pinned`/`sharedWith`、槽位容量与令牌有效性。
  2. 冲突与共享父源阶段（`stage=no-write-rejection`）：在读取或写入硬件前求取全持有者交集，上下限不相交报 `range-conflict`（`kIOReturnBusy`），涉及精确约束报 `exact-conflict`（`kIOReturnBusy`）；同一时钟多持有者请求变更父源或上游共享父时钟存在受约束子时钟且未获全部持有者 `allowParentChange` 授权时，直接报 `shared-parent-denied`（`kIOReturnNotPermitted`），全过程零读零写且保持既有约束与硬件寄存器不变。
  3. 硬件仲裁阶段（`stage=arbitration`）：到达频率已落在交集 `[effMin, effMax]` 且父源一致时直接 `rate-satisfied`（`stores=0`）；需改频时复用已验 `setClockRateInternal(..., log=false)` 委托至 `IOQcomGCC::setClockRate`，写后复核 `toHz` 落在交集内才提交新约束，任一失败保持旧约束不变。
- **独立诊断趟（`diagnoseRateArbitration`）**：排在 `diagnosePlls` 之后、`diag-done` 之前，不向 251/254 B 的 `rate-done` 行追加列；动态枚举首个 `kIOQcomCapSetRate` 样本（`cc1:0x5` `gcc_pdm2_clk_src`），由 `arb-a`／`arb-b` 依次演示 10 步场景（合法范围 `14.4–19.2 MHz` → 零写拒 `range-conflict` → 零写拒 `exact-conflict` → 零写拒 `shared-parent-denied` → 兼容重叠范围 `active=2` → `arb-a` 撤回 → `arb-b` 精确 `9.6 MHz` 真实两笔 store → `arb-b` 撤回 → `arb-a` 精确 `19.2 MHz` 真实两笔 store 复原 → `arb-a` 撤回 `active=0`），收尾 `phase=arb-done detail=arb-verified ... stores=4 active=0 writes=8`。
- **本地证据**：
  - 源码：仅改 `IOQcomClock.h/.cpp`（无新文件、无 ADT 变更、无新增 MMIO 写入口，写仍只经 `IOQcomGCC::writeRegister`）；
  - 主机夹具：`tools/tests/test-mh2lm-clock-rate-arb.py`（ASan/UBSan，真实 `IOReturn.h` 码表）覆盖无效约束/门控、`IOQcomGCC` 单/多消费者区间交集、冲突 `exact`/`min-max` 零读零写与旧票保留、撤回后真实改频与回退区间选择、同钟换源及上游共享父时钟未授权拒绝与双向授权通过、账本 `busy-holder` 拒绝、撤回控制器清理、表满/令牌回绕与 254 B 预算，全部 PASS；既有 6 套时钟测试（`clock-provider`/`dispcc-backend`/`clock-domain`/`clock-pll`/`rpmhcc-backend`/`gcc-backend`）全绿；
  - 变异检验：10 处独立变异（跳过冲突检查、合并 exact/range、跳过同钟换源检查、跳过上游父钟保护、忽略旧持有者授权、跳过撤回清理、跳过 exact 等式校验、跳过写后边界校验、跳过区间边界回退、跳过改频触发）10/10 全部由运行时断言打红；
  - ARM64 单编：以 0175 构建树真实 XNU 头文件在 `iokit/DEVELOPMENT` 下用 `clang++-19 -target arm64-apple-darwin` 编过 `IOQcomClock.cpp`／`IOQcomGCC.cpp`／`IOQcomDispCC.cpp`／`IOQcomRPMhCC.cpp`，四文件全部 `rc=0`，导出全部 9 个 C5-10 符号；
  - 审计器与自检：`audit-clock-log.py --c5-10`（蕴含 `--c5-07`）＋`make-c5-10-ring.py`＋`selftest-c5-10-auditor.py` 全绿（7 个 `IOReturn.h` 码值核对、20/20 实编产物行与合成环逐字节一致、15 变体 1 正 14 负全过）；`selftest-c5-07-auditor.py` 与 `selftest-c5-06-auditor.py` 回归全绿；
  - CircleCI 标记：`.github/workflows/circleci.yml` 新增 3 条 `require_marker`。
- **0176 真环收口（2026-12-06）**：
  - **产物与源码**：内核 `kernel.development.mh2lm` `18,148,152 B` / `cf90bb33…`（与包内 `SHA256SUMS` 一致），构建树全部 8 份时钟源码与仓库 `9d16c3b` 逐字节相同；打包 `out-bs/mk16k-0176.sh` 钉入 9 个 C5-10 符号与 14 条字面量（拿 0175 内核负向测试当场报缺 `__ZN19IOQcomClockProvider9rateEntryEjjyb`），19 张镜像两趟逐字节一致，主图 `boot-16k-0176-gpioirq-panel-pipeline.img` `35,545,088 B` / `981064ae…`（与 `…-dispcc.img` 同 SHA；ADT `8d69b945…` 与固件 `27e7a1d1…` 不变），FAT 抽回 `kernel.macho` 逐字节一致。
  - **真环审计**：`logs/sweetlog-0176-0.bin`（`ccbba7c2…`，`4,198,400 B`，`total=338359` / `flush_sequence=8` / 未回卷，4,031 行），进桌面、显示与触摸正常；跑十三旗标链（含 `--c5-10`）一次 `rc=0`（报告存档 `scratch/artifact-0128/device-log-review-0176-c5-10.json`）：`clock_error=0`、`error_inventory` 空、`baseline_drift` 空、`clock_warn=15`（较 0175 净增本卡 3 条预期冲突拒绝）、`clock_lines_total=180`（净增 20 行：`decode:5`/`rate-store:4`/`arb-req:7`/`arb-rel:3`/`arb-done:1`），`arb-*` 最长 232/254 B，全环最长仍为 `rate-done` 251/254 B。
  - **实测行（第 458～478 行）**：
    - 第 460 行 `arb-a` 合法范围 `14400000..19200000`：`result=0 stage=arbitration detail=rate-satisfied from=19200000 to=19200000 par=xo tok=1 act=1 st=0 p=0`；
    - 第 461～463 行 `arb-b` 连续三条零读零写拒绝：`range-conflict`（`-536870187`）、`exact-conflict`（`-536870187`）、`shared-parent-denied par=gpll0-main`（`-536870174`），期间零 `decode`、零 `rate-store`，`eff=14400000..19200000` 与 `act=1` 保持不变；
    - 第 464～465 行实时 `decode` 确认硬件仍在 `19200000`（`raw=0x80000000,0x100000`），`arb-b` 兼容范围 `9600000..19200000` 入表 `tok=2 act=2 st=0`；
    - 第 466 行 `arb-a` 撤回 `tok=1`（`act=1 eff=9600000..19200000`）；
    - 第 467～470 行 `arb-b` 更新 `tok=2` 为 `exact 9600000` → 实机落两笔 `rate-store`（`write=5 value=0x100003`、`write=6 value=0x80000001`）→ `rate-applied from=19200000 to=9600000 st=2 p=1`；
    - 第 471～476 行 `arb-b` 撤回，第 472 行实时 `decode` 回读证实硬件确在 `div=3 div2=4 hz=9600000 raw=0x80000000,0x100003`，随后 `arb-a` 复原 `exact 19200000`（`write=7 value=0x100000`、`write=8 value=0x80000001`、`st=2 p=1`）并撤回至 `act=0`；
    - 第 477～478 行 `phase=arb-done detail=arb-verified samples=1 requests=7 refusals=3 applied=2 restored=1 releases=3 stores=4 polls=2 active=0 writes=8` 与 `phase=diag-done ... writes=8` 对账一致（`evidence=proven`/`card_evidence=true`/`unexpected=false`）。
  - **双向不兜底实测成立**：0176 真环交 `--c5-07`（去掉 `--c5-10`）`rc=1`；0175 真环交 `--c5-10` `rc=1` 并报 `this ring predates C5-10`；`--c5-07` 仍收 0175（`rc=0`）。
  - **本卡证不到什么**：上游共享父子时钟树的跨时钟拒绝与双向授权切换由主机夹具 `test-mh2lm-clock-rate-arb.py`（T6 Part B）＋变异检验覆盖，本板当前仅有一个可 `setRate` 的 RCG 样本（`cc1:0x5`），实机验证的是单 RCG 多消费者与同钟换源拒绝及撤回后真实改频/复原。

### C5-11 协调一次 corner 提升后的升频

- **目标**：一个已验频点转换必须等真实供电／corner 提升完成后才执行升频。
- **前置**：C4-08 或等价已验电源接口、所需本地 setRate 卡、C5-10；资源有准确 rate-to-corner 表。
- **需求与边界**：仅一个 consumer／两个频点的 upward 转换；使用异步依赖，不跨 provider 持锁等待；没有电源能力时请求必须拒绝。
- **本地检验**：供电失败／Pending 时无升频，完成顺序正确；升频失败后不擅自降回不确定供电。
- **实机检验**：同一请求记录 power token 的完成早于 clock write，随后频点完成；单独保留回归。
- **预期结果**：一次升频的时序得到证明；不声称已完成自动 DVFS 策略。
- **失败归属**：C5-11 power-request／power-wait／clock-apply。

#### 实现与实机收口（0178 真环通过；0177 同步抓出共享 ARC 准入门缺陷）

- **真实 SM8150 rate-to-corner 表**：逐字转录自 `ref/android_kernel_lge_sm8150/drivers/clk/qcom/gcc-sm8150.c:585-590`，为 `IOQcomGCC` 的 `gcc_pdm2_clk_src`（`cc1:0x5`，归属 `vdd_cx`）填入 `cornerMaxHz[3] = {9600000ULL, 19200000ULL, 60000000ULL}`（`VDD_MIN`／`VDD_LOWER`／`VDD_LOW`），其余 6 条 GCC 时钟保持 `{0,0,0}`；`9.6 MHz → 19.2 MHz` 真实跨越 `MIN_SVS (48) → LOW_SVS (64)`。
- **抽象电源 corner 契约与异步升频引擎**：在 `IOQcomClock.h/.cpp` 新增 `IOQcomCornerLevel`、`IOQcomPowerCornerStatus`、抽象基类 `IOQcomPowerCornerProvider`、`IOQcomRateScaleOp` 与 `IOQcomClockProvider::{registerPowerProvider, withdrawPowerProvider, beginScaledRateUp, advanceScaledRateUp, scaleRateUp}`：
  1. `stage=power-request`（`beginScaledRateUp`）：在写任何时钟前检查已登记电源接口、表上限、必须为向上跃迁（`targetHz > fromHz` 且 `toCorner > fromCorner`）、`supportsCorner(toCorner)`，不持 `fLock` 发起异步 `requestCorner(toCorner, &ptok)` 并输出 `phase=scale-power-req`；缺电源接口／不支持 corner／未升频／超表均零写拒绝。
  2. `stage=power-wait`（`advanceScaledRateUp`／`scaleRateUp`）：不持 `fLock` 轮询 `copyCornerStatus(ptok)`，`Pending` 时绝不触碰时钟，`Failed`/`Uncertain`/`Timeout`/电源撤回时零时钟写退出；仅在真实 `kIOQcomPowerComplete`＋`confirmed=true` 后才落 `phase=scale-power-ack` 并进入时钟升频。
  3. `stage=clock-apply`：委托 C5-10 `requestRateConstraintInternal(..., Exact targetHz)` 经已验 `IOQcomGCC::setClockRate` 升频，输出 `phase=scale-apply ... power-held=1`；若时钟升频失败（约束冲突或 UPDATE 超时），**保持 `powerHeld=true` 且绝不自动降票**。
- **真实 RPMh ARC 电源桥接**：在 `IOQcomRPMhCC.{h,cpp}` 新增 `IOQcomRPMhCornerBridge : public IOQcomPowerCornerProvider`（在 `IOQcomRPMhCC::start` 注册、`stop` 撤回），仅向 `IOQcomClockProvider` 暴露 `kIOQcomDomainCX` 的 `kIOQcomCornerLowSVS`（映射到 `SweetDisplayLowSVS`，不虚报显示 ARC 链未覆盖的 `SVS`/`Nominal`/`Turbo`）；完成判据核验 `dst.state==SweetRPMhComplete && !dst.uncertain && (dst.known&(1<<SweetDisplayCX)) && dst.appliedLevels[SweetDisplayCX]>=64`（绝不把 `48` `MIN_SVS` 误认作 `64` `LOW_SVS`）。
- **独立诊断趟（`diagnoseRateScaleUp`）**：排在 `diagnoseRateArbitration` 之后、`diag-done` 之前，不触碰 251/254 B 的 `rate-done`；将 `cc1:0x5` 预置到 `9.6 MHz`（`MIN_SVS`），随后调用公开 `scaleRateUp(..., 19200000)` 走真实 `SweetRPMh`＋`IOQcomRPMhARC` 5 阶段链完成 `LOW_SVS (cx=64)` 后再写 `cc1:0x5` 回到 `19.2 MHz`，收尾 `phase=scale-done detail=scale-verified ... stores=4 power-held=1 writes=12`（最长行 218/254 B）。
- **本地证据（全部通过，尚未完成实机收口）**：
  - 主机夹具：`tools/tests/test-mh2lm-clock-scale-up.py`（ASan/UBSan，核对真实 `IOReturn.h` 码值、跨 provider 无锁可重入、`Pending`/`Failed`/`Uncertain`/`Timeout`/撤回零时钟写、时钟失败保留电源不降票、254 B 预算）PASS；`tools/tests/test-mh2lm-rpmhcc-backend.py` 新增端到端用例（验证合成 `cx=48` 被拒零写、`SVS` 被拒零写、SM8150 `cx=64` 经真实 `SweetRPMh`＋`IOQcomRPMhARC` 完成 `ARC ACTIVE ACK corner=1 cx=64` → `scale-power-ack` → `scale-apply` 严格序，且第二消费者 `SweetDisplayTurbo` 可叠加成功）PASS；其余 6 套既有主机测试全绿；
  - 变异检验：9 处独立变异全部由运行时断言打红（9/9 killed）；
  - ARM64 单编：以 0176 构建树真实 XNU 头文件与 `.CXXFLAGS` 用 `clang++-19 -target arm64-apple-darwin` 编过 `IOQcomClock.cpp`／`IOQcomGCC.cpp`／`IOQcomDispCC.cpp`／`IOQcomRPMhCC.cpp`，四文件全部 `rc=0`；
  - 审计器与自检：`audit-clock-log.py --c5-11`（蕴含 `--c5-10`）＋`make-c5-11-ring.py`＋`selftest-c5-11-auditor.py` 全绿（12/12 实编产物行与合成环逐字节一致、15 变体 1 正 14 负全过、与真 0176 环双向范围检查通过）；`selftest-c5-10`/`c5-07`/`c5-06` 回归全绿；
  - CircleCI 标记：`.github/workflows/circleci.yml` 新增 5 条 `require_marker`。
- **0177 实机发现与修复**：0177（内核 `3f61d780…`、`logs/sweetlog-0177-0.bin`）上 C5-11 本身一次跑通（第 483～509 行完成 `token=6 corner=1->1 cx=64 mx=128 mmcx=64 mask=0x7` → `scale-power-ack` → `write=11/12` → `scale-done writes=12`），但在随后第 2382～2425 行暴露出一个潜伏的多消费者缺陷：`SweetMDSS` 投 `SweetDisplayTurbo`（`token=11`）时因 C5-11 已将 `CX` 持于 `64`，ARC 只需抬 `MX`/`MMCX`（两阶段完成后 `known=0x7`、`cx=64 mx=384 mmcx=384`，但本次增量掩码 `acknowledged=0x6`），而 `SweetMDSSClock.inc:132` 误查了单次增量 `power.acknowledged==7u`，导致 `branch=7`（`NON_GDSC_AHB`）在准入门被拒（`admit gate=branch-unowned`）、画面停在日志帧。提交 `c242d22` 将其改为核验 `power.known==7u` 及三轨 `appliedLevels>=levels`（且 `levels>0`），并在 `test-mh2lm-rsc-clock-votes.py` 补入共享 ARC 回归用例与负向用例（5 套 MDSS/时钟主机测试＋`SweetMDSS.cpp` ARM64 单编全过）。
- **0178 真环收口（2026-12-06）**：
  - **产物与源码**：内核 `kernel.development.mh2lm` `18,185,920 B` / `4693881c…`（与包内 `SHA256SUMS` 一致），构建树全部 8 份时钟源码与 `SweetMDSSClock.inc` 与仓库 `c242d22` 逐字节相同；打包 `out-bs/mk16k-0178.sh`（沿用 0177 的 14 符号门＋14 字面量门，0177 曾拿 0176 内核负向测试当场报缺 `__ZN25IOQcomPowerCornerProvider10gMetaClassE`），19 张镜像两趟逐字节一致，主图 `boot-16k-0178-gpioirq-panel-pipeline.img` `35,545,088 B` / `3275a4f8…`（与 `…-dispcc.img` 同 SHA；ADT `8d69b945…` 与固件 `27e7a1d1…` 不变），FAT 抽回 `kernel.macho` 逐字节一致。
  - **真环审计**：`logs/sweetlog-0178-0.bin`（`b2a96f73…`，`4,198,400 B`，`total=349053` / `flush_sequence=8` / 未回卷，4,131 行），进桌面、亮屏与触摸正常；跑十四旗标链（含 `--c5-11`）一次 `rc=0`（报告存档 `scratch/artifact-0128/device-log-review-0178-c5-11.json`）：`clock_error=0`、`error_inventory` 空、`baseline_drift` 空、`clock_warn=15`（与 0176 持平，零新增 WARN）、`clock_lines_total=192`（较 0176 净增 12 行：`decode:4`/`rate-store:4`/`scale-power-req:1`/`scale-power-ack:1`/`scale-apply:1`/`scale-done:1`），`scale-done` 217/254 B，全环最长仍为 `rate-done` 251/254 B。
  - **实测行（第 485～517 行与第 2296～2337 行）**：
    - 第 486～490 行：两次实时 `decode` 确认 `cc1:0x5` 到达 `19200000`，预置两写 `write=9 value=0x100003`、`write=10 value=0x80000001` 将时钟置入 `9600000`（`div=3 div2=4`，`MIN_SVS`）；
    - 第 491～510 行：`IOQcomRPMhCornerBridge` 触发 `SWEET RPMH ARC: supplies=3` 与 `dispatch kind=display-corner client=2 resource=0 token=6` → 5 阶段 `guards=2 targets=2/2/2`（`cx=7, mx=7, mmcx=2, mx=2, cx=2`）→ 第 510 行 `SWEET RPMH: token=6 display ARC ACTIVE ACK corner=1 cx=64 mx=128 mmcx=64 mask=0x7`；期间（第 499～511 行）零 `rate-store`；
    - 第 511～516 行：第 511 行 `phase=scale-power-ack ... ptok=6 level=64 polls=1` → 第 512 行实时 `decode` 证实硬件仍在 `9600000` → 第 513～514 行才落升频两写 `write=11 value=0x100000`、`write=12 value=0x80000001` → 第 515 行 `phase=scale-apply ... ptok=6 rtok=5 from=9600000 to=19200000 st=2 p=1 power-held=1` → 第 516～517 行 `phase=scale-done detail=scale-verified ... stores=4 polls=2 power-held=1 writes=12` 与 `phase=diag-done ... writes=12` 对账一致（`evidence=proven`/`card_evidence=true`/`unexpected=false`）；
    - 第 2296～2337 行：`SweetMDSS` 随后叠加 `SweetDisplayTurbo`（`token=11`，2 阶段 `mx=6, mmcx=6`，`mask=0x6`、`cx=64 mx=384 mmcx=384`），`branch=7`（`NON_GDSC_AHB`）顺利通过共享 ARC 聚合门并完成显示托管接管。
  - **双向不兜底实测成立**：0178 真环交 `--c5-10`（去掉 `--c5-11`）`rc=1`；0176 真环交 `--c5-11` `rc=1` 并报 `this ring predates C5-11`；`--c5-10` 仍收 0176（`rc=0`）。
  - **本卡证不到什么**：供电 `Pending`/`Failed`/`Uncertain`/`Timeout` 零时钟写与时钟失败不降票由主机夹具 `test-mh2lm-clock-scale-up.py`＋9/9 变异检验覆盖，真机仅实证了正常 upward 时序（`ARC ACTIVE ACK` → `scale-power-ack` → `rate-store` → `scale-apply`）；本卡不声称物理芯片电压测量或自动 DVFS 策略，降频后降票由 C5-12 承担。

### C5-12 协调一次降频后的 corner 降低

- **目标**：只有本地降频及依赖要求确认后才降低该消费者的 corner 票。
- **前置**：C5-11；低频点及共享电源聚合要求均可核实。
- **需求与边界**：只 downward 转换；其他使用者需要高 corner 时保留聚合需求。时钟状态不确定时不降供电，不把撤票等同物理降压。
- **本地检验**：clock 失败／Pending 禁止降低票、另一个用户仍需高 corner、降票失败保持已知频率和不确定票状态。
- **实机检验**：记录 clock 完成早于降低票；本方低票与电源聚合结果分开，硬件实际电压无测量时不推断。
- **预期结果**：一次降频／降票合同闭合，供电与时钟失败可分辨。
- **失败归属**：C5-12 clock-lower／shared-requirement／corner-lower。

#### 实现与实机收口（0179 真环通过）

- **公开降频／降票协同契约**：在 `IOQcomClock.{h,cpp}` 扩展 `IOQcomPowerCornerStatus`（新增 `ownCorner`/`aggregateCorner`/`aggregateRetained`，将本方低票与共享聚合结果分开报告）、扩展 `IOQcomPowerCornerProvider`（`supportsLowerCorner`/`lowerCorner`/`retainSharedPeerCorner`，默认 `kIOReturnUnsupported`）、新增 `IOQcomRateScaleDownState`/`IOQcomRateScaleDownOp` 与 `IOQcomClockProvider::{beginScaledRateDown, advanceScaledRateDown, scaleRateDown, sharedDomainRequiredCorner}`：
  1. `stage=clock-lower`（前置门控＋本地降频）：在动硬件前拒绝非法/非 downward/未跨 corner/缺电源降票能力/到达频率未知；随后先经 C5-10 `requestRateConstraintInternal` 降频至目标低频（`19.2 → 9.6 MHz`），若时钟降频失败（冲突拒绝、UPDATE 超时或 CFG 回读分歧导致状态不确定），**严禁发起任何降票调用**（`lowerCalls=0`）。
  2. `stage=shared-requirement`（同供电域跨时钟共享检查）：在锁外检查同域其他活跃时钟约束（`sharedDomainRequiredCorner`）；若有其他时钟仍要求更高 corner，则保留聚合需求不向电源层降票（`detail=shared-clock-requires-corner`, `retained=1`）。
  3. `stage=corner-lower`（异步无锁降票）：严格在 `scale-down-clock` 完成行之后、不持 `fLock` 调用 `lowerCorner` 并异步轮询 `copyCornerStatus`；将本方低票（`own=min-svs`）与共享聚合（`agg=low-svs level=64 retained=1` 或独立 `agg=min-svs retained=0`）分开记账且不推断物理电压；若降票提交/轮询失败、超时、不确定或电源撤回，**保持已确认的低频不回滚**并标记 `powerUncertain=true`。
- **真实 RPMh ARC 降票与共享同侪桥接**：在 `IOQcomRPMhCC.cpp` 为 `IOQcomRPMhCornerBridge` 实现 `supportsLowerCorner`/`lowerCorner`（仅在持有已投票时经 `SweetRPMh::requestDisplayPower(fClient, SweetDisplayOff)` 退回本方投票）与 `retainSharedPeerCorner`（挂载独立第二客户端 `fPeerClient` 持有共享 `LOW_SVS` 底线，避免温接管期间把共享显示 ARC 聚合拉到 OFF，并在真机上形成 `ARC corner=0->1 stages=0` 的本方降票＋聚合保留实证）。
- **独立诊断趟（`diagnoseRateScaleDown`）**：排在 `diagnoseRateScaleUp` 之后、`diag-done` 之前（不触碰 251/254 B 的 `rate-done`）；通过独立同侪客户端持有共享 `LOW_SVS` 底线，再调公开 `scaleRateDown` 先将 `cc1:0x5` 降至 `9.6 MHz`（`write=13/14`）、后降本方票（`token=8`, `own=min-svs agg=low-svs level=64 retained=1`），最后在共享底线保护下将 `cc1:0x5` 复原回 `19.2 MHz`（`write=15/16`），收尾 `phase=scale-down-done detail=down-verified ... stores=4 writes=16`（218/254 B）。
- **本地证据（全部通过，尚未完成实机收口）**：
  - 主机夹具：`tools/tests/test-mh2lm-clock-scale-down.py`（ASan/UBSan，覆盖前置门、时钟冲突/UPDATE超时/回读分歧零降票、跨时钟共享域保留、严格先钟后电与无锁可重入、独立降票与共享保留两态、提交/失败/不确定/超时/撤回保留已知低频＋电源不确定、`diagnoseRateScaleDown` 254 B 预算）PASS；`tools/tests/test-mh2lm-rpmhcc-backend.py` 新增经真实 `SweetRPMh`/`IOQcomRPMhARC` 的 C5-11→C5-12→MDSS Turbo 端到端链路 PASS；`test-mh2lm-clock-scale-up.py` 回归 PASS；
  - 变异检验：9 处独立变异 9/9 全部由运行时断言打红；
  - ARM64 单编：以 0178 构建树真实头文件与 `.CXXFLAGS` 交叉编译 `IOQcomClock.cpp`/`IOQcomGCC.cpp`/`IOQcomDispCC.cpp`/`IOQcomRPMhCC.cpp`，4/4 `rc=0`；
  - 审计器与自检：`audit-clock-log.py --c5-12`（蕴含 `--c5-11`）＋`make-c5-12-ring.py`＋`selftest-c5-12-auditor.py` 全绿（12/12 实编产物行逐字节一致、16 变体 1 正 15 负全过、与真 0178 环双向范围检查通过），`c5-11`/`c5-10` 回归自检全绿；
  - CircleCI 标记：`.github/workflows/circleci.yml` 新增 4 条 `require_marker`。
- **0179 真环收口（2026-12-06）**：
  - **产物与源码**：内核 `kernel.development.mh2lm` `18,203,392 B` / `2e44b28a…`（与包内 `SHA256SUMS` 一致），构建树全部 8 份时钟源码与 `SweetMDSSClock.inc` 与仓库 `c450660` 逐字节相同；打包 `out-bs/mk16k-0179.sh` 钉入 11 个 C5-12 符号与 12 条字面量（拿 0178 内核负向测试当场报缺 `__ZNK25IOQcomPowerCornerProvider19supportsLowerCornerEj`），19 张镜像两趟逐字节一致，主图 `boot-16k-0179-gpioirq-panel-pipeline.img` `35,545,088 B` / `38a7853c…`（与 `…-dispcc.img` 同 SHA；ADT `8d69b945…` 与固件 `27e7a1d1…` 不变），FAT 抽回 `kernel.macho` 逐字节一致。
  - **真环审计**：`logs/sweetlog-0179-0.bin`（`74447e1a…`，`4,198,400 B`，`total=363675` / `flush_sequence=11` / 未回卷，4,317 行），进桌面、亮屏与触摸正常；跑十五旗标链（含 `--c5-12`）一次 `rc=0`（报告存档 `scratch/artifact-0128/device-log-review-0179-c5-12.json`）：`clock_error=0`、`error_inventory` 空、`clock_warn=15`（与 0178 持平，零新增 WARN）、`clock_lines_total=204`（较 0178 净增 12 行：`decode:4`/`rate-store:4`/`scale-down-clock:1`/`scale-down-power-req:1`/`scale-down-power-ack:1`/`scale-down-done:1`），`scale-down-done` 219/254 B，全环最长仍为 `rate-done` 251/254 B。
  - **实测行（第 517～535 行与第 2347～2354 行）**：
    - 第 517～519 行：独立第二 `SweetRPMh` 客户端（`client=3`）以 `token=7 corner=1->1 stages=0` 持有共享 `LOW_SVS` 底线；
    - 第 520～525 行：三次实时 `decode` 确认 `cc1:0x5` 位于 `19200000`，先落降频两写 `write=13 value=0x100003`、`write=14 value=0x80000001` 将时钟降至 `9600000`，第 525 行 `phase=scale-down-clock result=0 stage=clock-lower detail=clock-lowered rtok=6 from=19200000 to=9600000 st=2 p=1`；
    - 第 526～530 行：严格在 `scale-down-clock` 之后，`client=2` 发起 `token=8 corner=0->1 stages=0` → 第 528 行 `SWEET RPMH: token=8 display ARC ACTIVE ACK corner=1 cx=64 mx=128 mmcx=64 mask=0` → 第 529～530 行 `scale-down-power-req` 与 `scale-down-power-ack ... own=min-svs agg=low-svs level=64 retained=1 ptok=8 polls=1`（本方低票与聚合结果分开报告）；
    - 第 531～535 行：第 531 行实时 `decode` 证实硬件确在 `9600000`（`div=3`），随后复原两写 `write=15 value=0x100000`、`write=16 value=0x80000001` 回到 `19200000`，第 534～535 行 `phase=scale-down-done detail=down-verified ... stores=4 polls=2 writes=16` 与 `phase=diag-done ... writes=16` 对账一致（`evidence=proven`/`card_evidence=true`/`unexpected=false`）；
    - 第 2347～2354 行：`SweetMDSS` 叠加 `SweetDisplayTurbo`（`token=13`，2 阶段 `mx=6, mmcx=6`，`mask=0x6`）正常接管亮屏。
  - **双向不兜底实测成立**：0179 真环交 `--c5-11`（去掉 `--c5-12`）`rc=1`；0178 真环交 `--c5-12` `rc=1` 并报 `this ring predates C5-12`；`--c5-11` 仍收 0178（`rc=0`）。
  - **本卡证不到什么**：时钟失败/不确定禁止降票、跨时钟共享域保留、无同侪独立降票以及降票失败保持已知低频＋电源不确定由主机夹具 `test-mh2lm-clock-scale-down.py`＋9/9 变异检验覆盖；真机实证的是先降频后降本方票＋共享同侪保留聚合的正常时序，不推断物理芯片电压下降。
