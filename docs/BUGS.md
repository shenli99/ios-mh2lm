# MH2LM 遗留与回归 Bug 台账

更新：2026-12-17。

这里记录已有功能基本实现后，在后续使用或其他阶段测试中暴露的问题。与当前大目标的实施计划
独立维护：发现 bug 不自动重开原任务，也不自动插入 framebuffer 的步骤或成为其验收前置。
需要安排修复时单独确定范围。若故障使当次测试失去有效输入，应标明该段证据的局限。

用户于2026-11-09决定暂缓插电后锁屏缺时间，登记为BUG-003，继续显示F1架构重构。
滑条区域半透明颜色异常仍由[显示计划](FRAMEBUFFER-PANEL-PLAN.md)保留；不要求先消除
这些已知画面差异才开始F1，也不把暂缓处理写成修复或F0完整验收。

## TLMM源码审查待修项（2026-11-21）

以下使用独立能力清单编号，均只完成源码核实，**未修复、没有对应实机故障证据**；b32已验普通运行结论保持，不把历史复位/stray归因于这两项：

- [TLMM-C01：MUX字段宽度与范围](TLMM-CAPABILITIES-AND-GAPS.md#tlmm-c01)：现有0x7掩码只处理三位，参考功能选择需要四位；高位残留会使单字段切回GPIO失败或解码失真。
- [TLMM-C02：运行期island普通写防护](TLMM-CAPABILITIES-AND-GAPS.md#tlmm-c02)：申请/相关入口有只读检查，但已持有AGPIO普通写快路径未统一复核接管状态。

完整能力、功能扩展缺口、依据和后续验证要求见[TLMM能力清单](TLMM-CAPABILITIES-AND-GAPS.md)。本次不重编号或改写既有BUG历史。

## 总表

| 编号 | 模块 | 问题 | 状态 | 影响 |
|---|---|---|---|---|
| BUG-001 | DWC3 / USB CDC-ACM | 反复插拔后 Windows 偶发无法识别设备 | **✅ 已修复并实机闭环（`0339–0340` / `4950a0a0`, `fc2f75bc`）**：双 PHY 唤醒守卫 + PHY-awake DCTL 软复位 + FS/HS MPS 动态切换，实测 3/3 拔插 0 `[ERROR]` 恢复 500 mA | 已解决 |
| BUG-002 | SPMI interrupt mux / 电池 / 按键 | drain 收尾 pending 被判永久故障，隔离 group 后失去插线或按键唤醒 | 代码已修复（0178 / 41a0efa）；后续正常使用观察，不安排专项复测 | 电池事件停止、禁充、百分比停留；按键失效后息屏无法唤醒 |
| BUG-003 | 锁屏 / 充电过渡 / 显示接口 | 插电大充电图标消失后锁屏缺少时间，拔电恢复 | 未修复；按用户要求暂缓 | 锁屏中央时间显示；不阻塞F1架构重构 |
| BUG-004 | 电池输入采样 / runtime3 | 电脑USB输入波动时，USB快照校验失败与恢复引发反复停充/启充，充电图标闪烁 | 未修复；0121a5两档同链复现，新MDSS后端非必要条件 | 充电控制及UI稳定性 |
| BUG-005 | 用户态DriverKit / Jetsam | driverkitd启动时因单进程内存上限被终止 | 未修复；0121a10/0121a11同签名，具体上限及触发原因待查 | 用户态DriverKit服务未正常持续运行；当前可见功能影响未确认 |
| BUG-006 | console ring / 实时日志 | USB日志偶发16个NUL，对应持久日志完整；ring预留计数先于写入发布 | 未修复；源码发布竞态已确认，实机单次损坏的唯一归因待核实 | 局部日志字节完整性；a33两次唤醒完成证据有效 |
| BUG-007 | 唤醒画面 / 锁屏切换 | 点亮屏幕先短暂显示息屏前画面或旧开机日志，再切换锁屏 | **✅ 已修复并实机闭环（`0343` / `6dd8b01a`）**：`SweetFBService.inc` 息屏完成时将 Buffer A 清零为纯黑 + `dsb oshst`，唤醒从纯黑淡入锁屏 | 已解决 |
| BUG-008 | 首次亮度状态 | 刚进桌面滑条与亮度不符，拖动后及唤醒后正常 | 未修；确认未知初始亮度被发布成最大值，UI因果待取证 | 显示首次接管/亮度发布欠项 |
| BUG-009 | 音量指示 | 按键HUD与控制中心滑条不一致 | 未修；音量类别/路由与状态来源待核实 | 输入已送达，未证明实际输出音量异常 |
| BUG-010 | 触摸 IRQ / 共享中断控制器 | 每次触摸中断都带走 `IOSharedInterruptController::disableInterrupt`，同一线程重入 `controllerLock` 触发递归 hwlock panic | 代码已修复（3018be8）；b15 实机待验 | 触摸中断后系统 panic，桌面无触摸 |
| BUG-011 | 打包 / 设备树（ADT） | 0121b15 镜像嵌入了未派生的基础 ADT，`sweet,mdss`/`panel-pins`/`touch-panel` 节点全部缺失，面板与触摸 nub 不匹配，scanout 退化为 ABL 预置像素并在第一次 coordinated off 冻结 | 已修复；脚本改为现场派生并加节点/参考哈希守卫，r2 镜像重打 | 无触摸、无 MDSS 后端、进桌面后画面冻结 |
| BUG-018 | 基带 / `IOQcomBaseband` (`B2`) | 开关飞行模式（`DMS LPM 1 → ONLINE 0`）后基带暂驻 `reg=2 LIMITED`（`n4d.39=2`，状态栏四灰点），重启可恢复；冷启动 100% 正常 `reg=1` | 未修复；`0390` `B2` 收官留存，计划在后续基带迭代排查 | 手动开关飞行模式后需重启才能恢复 4G `FULL SERVICE`；不阻塞 `B3` IPA v4.1 |
| BUG-019 | GPU / `HakiosMetal` / 显示 | 唤出系统键盘时屏幕右下角安全区偶现闪烁矩形（`VID_20261216_205751.mp4`） | 未修复；排入后续 GPU/显示专项 | 仅唤出键盘瞬间右下角局部闪块，不影响输入与 60 Hz 流畅度 |

## BUG-001：USB 多次插拔后无法识别

**背景与发现阶段**

USB gadget（设备侧 CDC-ACM 功能）和 IRQ 收发基本可用；此问题在旧轮询驱动中已经出现，
0114a11 IRQ 测试时再次报告。用户在 0120a6 也明确指出第二次插电脑识别失败是已知 bug。
不能仅凭重连失败将其归因于 IRQ 化。

**触发与现象**

- 手机启动后连接电脑，正常枚举并使用 ACM，然后反复拔插。
- 达到不固定次数后，Windows 提示“未识别的 USB 设备”，后续 ACM 日志连接可能不能恢复。
- 触发次数、线缆/主机依赖、是否必须重启手机才能恢复，尚未形成稳定复现矩阵。

**证据与已确认项**

- 历史日志：`work1/logs/sweetlog-0114a11-usb-irq.bin`，SHA256
  `eb2274f725285048fd27e1c2acde92e68ca052443d47e1a30c1e97ae4731de47`。
  既有分析记录：初期 ACM 配置成功两次，之后有 13 次额外 reset/connect，未再成功配置 ACM；
  真实 DWC3 IRQ 的 hit/ack/rearm 已有证据。
- 详见 [USB IRQ 基线](USB-IRQ-HARDWARE-BASELINE.md)及 `NOTES.md` 的 0114a11 记录。
- 0121 普通档尾部仍可见反复 bus reset/connect 和 `ep0 cmd 0x6 status 1`，
  不能单凭这些条目确定 USB 故障根因，也不能将它们与 PMIC 隔离视为同一 bug。

**待查方向（不是已证实根因）**

旧 reset 路径对端点/传输资源的清理不完整，是既有源码分析提出的候选原因。
`ep0 cmd 0x6 status 1` 也曾出现在可工作的路径中，不能独立作为故障判据。
安排修复时需核对当时版本的 disconnect/reset、EP0 setup 重挂、端点 transfer resource 和
ACM 配置生命周期，并结合主机枚举结果判断。

**当前处理与关闭条件**

不为此重做已经通过的轮询/IRQ A/B；复现时可用持久日志继续取证，不能假定实时 ACM 可用。
关闭前应给出修复提交及实机证据，记录主机/线缆、插拔次数和每次枚举结果，覆盖首次连接、
多次重连、ACM 实际收发；确认没有引入 IRQ、按键、触摸或电池事件退化。
目前无已确认的修复或通用恢复办法。

## BUG-002：PMIC 持续 pending 后电池/按键组被隔离

**背景与发现阶段**

按键 IRQ、电池 IRQ 和 runtime3 基础充电已分别取得功能成功证据。
在后续 framebuffer F0 的 0121 普通档中，用户报告一次插线 UI 未更新，之后息屏再无法通过
插线或电源键亮屏，只能强制重启。作为已实现功能的后续故障独立跟踪，
不据此推翻此前功能成功记录；目前也没有证据证明由显示补丁直接引入。

**证据**

- 普通档：`work1/logs/sweetlog-0121-fb-trace.bin`，SHA256
  `a6fb9e52dc3b55766918e6197f5109b3f0b99c222ed35014b32daea92a05e235`。
- 对照档：`work1/logs/sweetlog-0121-fb-trace-preserveoff.bin`，SHA256
  `fd2ac55aed53ef85aa81071b661b060e5edd92eb8e38bac1283930e8aa1687e6`，此档未记录同类错误。
- 源码版本 d58e7fc / 0170；完整分析、解码行号及证据边界见
  [0121 F0 报告 §3–4](FRAMEBUFFER-F0-0121.md#3-无法唤醒直接故障链已证实)。

**已确认故障链**

1. 普通档解码第 6436 行，`battery-usbin group=1 apid=269 bit=4 status=0x10`：
   mux drain 后仍 pending，判为 stuck，隔离电池 group 1。
2. 第 6463–6467 行，电池 consumer detach；关闭充电命令成功，撤回 external/charging，
   停止有效电池事件更新，保留最后 99%。
3. 第 6618 行，`power group=0 apid=248 bit=0 status=0x1` 同样触发隔离；
   按键 consumer detach、工作线程停止，释放已按下的 HID 键。
4. 第 6635 行 display off；其后触摸、USB 和用户态仍活动，但插线和电源键的事件来源均已失效。
   持久日志未记录 panic，不能将此现象描述为已证实的全内核死锁。

**“pending 堵塞”的准确边界**

现有实现立即 drain 最多 4 遍，末尾仍 pending 就隔离相关 group。
本次没有 ACK 写失败、SPMI timeout 或 poisoned lane 日志；因此已确认的是
**pending 判定触发永久隔离与功能停止**，尚未证明某把锁堵塞或某笔 SPMI 命令卡死。
新边沿、清除传播延迟、持续真实 pending 等仍待区分。
保留像素档一次未复现，不能宣称 preserveoff 修好了这个 bug。

关联的 99%→97%：故障前最后原始 MSOC 为 0xfe（99%），下一启动首样本为 0xfa（97%）。
故障后没有有效遥测，真实消耗与电量计重估的贡献未知；暂不另立一个已定因的电量 bug。

**0121a3 后续复现（2026-11-09）**

`work1/logs/sweetlog-0121a3-fb-contract-baseline.bin`，SHA256
`4285dcace17adcea7ccaba14b2184ec4b1eef00fbb2b9776ee34cad141ac900e`。
第5281–5287行再次触发电池group1隔离，这次是APID271的Type-C RID/CC/VBUS/attach，
bit0/2/4/5、status=0x35；第5314–5319行consumer失败、禁充、撤回输入状态，保留97%。
此次未见按键group0隔离，之后仍有亮屏/触摸活动；没有据此证明全内核死锁。
实验档未复现，但两档时长/操作次数不同，不能把这项差异当0173的修复效果。
详见[0121a3显示实验报告](FRAMEBUFFER-CONTRACT-0121A3.md)。继续独立排期，不扩入显示修复。

**0121a4 第一轮再次复现（2026-11-09）**

`work1/logs/sweetlog-0121a4-fb-contract-proof1.bin`，SHA256
`d6f3989e8511b282ca546fdfe5cdf71a4bfdc2076d38a6fb0d4dbd9638f3d9ff`。
第3165行Type-C RID/group1/APID271/bit0 status=0x1仍pending，第3166–3168行隔离电池组；
第3205–3210行consumer退出、禁充并撤回输入，保留96%。之后无新电池refresh，按键group0
未隔离，后面仍有power IRQ/HID和显示提交。用户确认“插电/UI无反应，电源能唤醒”，
与组隔离边界一致，不认定全内核死锁。
第二轮无同类ERROR/WARN，不能当修复效果。详见[0121a4报告](FRAMEBUFFER-PROOF-0121A4.md)。

**0121a9 / F2再次复现（2026-11-09）**

用户报告旧充电bug再次出现。`work1/logs/sweetlog-0121a9-fb-power-dcs.bin`，SHA256
`f02beab6ad0b0d9fbf2882ba0d73ae3a8205fbd49c22c1910ba120a7df4810ca`，未回卷。
解码4690行`battery-typec-cc group1 APID271 bit2 status0x4`在drain后仍pending；
4691–4693行触发group1隔离。已有在途采样id43在其后完成；4722行电池连接撤回，
4723行disable命令回读actual0，4724–4727行consumer失败、撤回external/charging并
保留93%。之后无新电池refresh。不能把在途id43误记为隔离后已恢复电池事件。

按键group0未隔离，之后仍有power/volume-down HID和触摸；4738/4774、4896/4908、
4923/4937三组MDSS off/on均成功。该故障发生在第一条实际DCS关屏之前；启动2270行
只有幂等ON前端日志，没有对应硬件事务。不能归因于该关屏命令，也不据此完全排除负载/
配置的间接影响；无SPMI timeout或panic证据，不称全内核死锁。隔离后的插拔唤醒结果
无有效电池事件来源，不能拿来判定面板电源成功或失败。F2电源键路径证据仍有效。

此处只更新旧bug记录，不在F2里更改mux/充电策略；源码细节和显示结果见
[F2实测](FRAMEBUFFER-POWER-F2.md)。当时尚未确定pending原因；后续源码/计数诊断见下一节，BUG-002保持未修复。

**2026-11-09 独立诊断：确认软件误隔离缺陷**

用户在F2长测期间要求排查，详见[BUG-002根因报告](BUG-002-MUX-PENDING.md)。
0121a9 work88总ACK计数仅123→125，对应USBIN和CHGR；电池hit不受按键预算限制，
没有CC ACK。CC在扫描收尾才被观察到，随后直接隔离，不能称“CC清四次仍失败”。
当前`stillPending`分支不要求故障位曾被ACK，就永久撤回整个group。
实际mux源码host注入一个末尾新CC，同样0次CC ACK即隔离；正常分五批处理5个CC无隔离。
四遍均清成功后又到新事件也可触发误隔离；没有模拟锁故障、超时或poisoned lane。
因此已确定功能永久失效的软件源头；真实CC晚到是新边沿还是传播延迟仍未知，
历史每个实例不自动全部定因。ACK先arb后PMIC与LG一致，CC触发极性也匹配LG DTS。
仅新增诊断/复现工具，尚未修复内核，未改变0121a9镜像或F2长测。

**2026-11-09 修复记录：0178 / `41a0efa`**

补丁[0178-mh2lm-mux-pending-rearm.patch](../xnu/patches/0178-mh2lm-mux-pending-rearm.patch)
仅修改`drainPending()`收尾：汇总4个`drainMasks`为局部`everAcked`，将末尾pending按route
分为已ACK后再次观察到、该批次未ACK而新观察到两类；两类都不作为不可恢复故障，走既有
GIC rearm，由下一次drain处理。不会因这两类pending增加`faultCount`或隔离group。
保留四遍扫描、`ackRoute()`返回值语义、ACK失败的`disableHardware()`以及隔离调用点；
无新成员/全局状态。原有无处理、非维护、无pending的异常分支保留。

验证：0121a9源码strict apply、函数收尾以外字节完全一致；实际源码consumer suite及
80次生命周期竞态通过，包含ACK timeout仍poison并报告失败。ASan/UBSan修复回归覆盖
末尾CC、空遍后CC、四遍后的第5个CC：下一次drain处理成功、无隔离、`faultCount=0`，
按键仍可工作；host显式递送下一次IRQ，尚不能代替真机电平重触发证据。
底稿`work1/scratch/bug002-fix/{make-patch.py,verify-pending.py,pending-regression.txt,consumers.txt}`。
详细实现与限制见[根因/修复报告](BUG-002-MUX-PENDING.md#修复记录0178--41a0efa)。

**后续观察政策（用户2026-11-09决定）**

代码修复完成，后续随正常使用观察；不再为BUG-002安排专项复测、重复插拔或新一轮对照，
也不把它作为显示后续阶段的测试前置。复发时由用户反馈，再核对当时镜像版本和日志。
尚无包含0178的新内核实机证据，不标为“已实机验证修复”。真正持续活动但每次ACK成功
这一边界本轮不另做识别，保留既有风暴保护，不宣称所有硬件stuck情形均已解决。

同日0121a9长测日志未复现隔离，但运行的是修复前镜像，只计显示长测成功，不能作为
0178修复生效的证据；详见[F2长测](FRAMEBUFFER-POWER-F2.md#0121a9-长测手动息屏后正常唤醒)。

## BUG-003：插电充电过渡后锁屏缺时间（暂缓）

**决定与范围：** 用户2026-11-09明确要求“先不管他，进入后续计划，把这个异常记录”。
暂停围绕该现象的模式元数据/用户态fallback根因排查和重复像素测试，进入显示F1分层重构。
本条不与BUG-002的电池事件退出合并，也不把关机滑条半透明颜色异常认作同一根因。

**最新现象：** 0121a4第二轮中，息屏插电后大充电图标消失，后续锁屏缺时间；原本亮屏
插电也出现同样情况。息屏拔电后时间正常，取消关机后的锁屏本轮正常；不能继续将“取消
关机后必然缺时间”当固定症状。用户没有报告本轮滑条半透明颜色是否改善。

**证据：** `sweetlog-0121a4-fb-contract-proof2.bin`，SHA256
`722c8986be2b2aa8683baf90ffe5ac86dfc01fd29176f9a75cf13216639d2655`。
样本20–27、ID151→370、单调时间164.031–171.363s，源复制后的自有layer/组帧/扫描内存
回读均全黑，421200个ROI像素逐一比较、diff0，同请求ID/seq、完整覆盖、rc0。正常启动和
拔电阶段同一区域有非黑内容；不再要求为了证明该区域会有内容而重复上机。
详见[0121a4实测](FRAMEBUFFER-PROOF-0121A4.md)；早期证据见0121/0121a2/0121a3报告。

**已确认与未确认：** 这些提交的黑区域已存在于驱动收到的源快照，不能归因于后续CPU
组帧/写屏漏拷。仍未定位到SpringBoard、CA或显示接口返回值；ROI统计不识别时间文字，
不是硬件完成fence，未独立核对同版原生iPhone的完整充电过渡UI。保留证据，不宣布根因已定。

**后续处理：** F1测试将其作为现有基线，记录是否变化，不以它未消失判定架构迁移失败。
独立恢复排查时再核对用户态页面状态、显示模式/能力返回与合成选择；不强制重放旧时间。
关闭前需独立修复提交及实机插电/拔电/正常锁屏对照，证明显示恢复且输入/充电不退化。

## BUG-004：电脑USB充电状态反复闪烁

发现于0121a5 SweetMDSS档；用户确认连接电脑USB口，随后同核baseline也成功复现。
日志`sweetlog-0121a5-fb-service-mdss.bin`，SHA256
`770a8164c2d66ad75053919c4191da80344aff7df8735c23d4fd0bdf18e80b16`。
详见[实测与源码诊断](FRAMEBUFFER-SERVICE-0121A5.md)。

**已确认：** 349份snapshot，771次USBIN UV route命中；62份USB字段VERIFY(-12)，
61次因遥测无效停充，整份日志累计67次启充。id28（4238–4247行）USB0x15/-12→
ENABLE0，id29（4267–4284行）USB0x10/0→9步重新启充；原始CHGR状态亦反复变化。
不是单纯画面闪烁。策略将完整USB字节前后不一致变成SB_USB无效，并立即关闭充电；
下一次有效采样恢复启充，遥测路径不触发命令失败的5秒退避。

**baseline对照：** `sweetlog-0121a5-fb-service-baseline.bin`，SHA256
`05b5ae79eaa5e41b32e18e3a8b9b23bc65158d89dbe84d7666a0589191296e09`。
未回卷；第332行确认sweetmdss=0，旧显示路径探针和DCS工作。301份快照、61份USB
VERIFY(-12)、59次遥测失效停充、64次启充，698次UV/772次CHGR route命中；639条命令
error均0，无mux隔离/SPMI timeout/panic。样本22（3585–3594行）无效→停充，
样本23（3614–3631行）有效→重新启充，与mdss故障链一致。
因此新SweetMDSS后端不是触发故障的必要条件，不归为该后端专属回归；不证明旧内核已复现。

**0121a7复现补充：** `sweetlog-0121a7-fb-state-gated.bin`，SHA256
`6cb1c9f504fb4c67543e565dbcaec0d079e7add1b168941873b388ff83b3a449`。
未回卷，146份样本，30份USB VERIFY(-12)，30次step2/reasons0x1、32次step1，另1次
step2/reasons0x2；352次UV路由命中。解码4000行id10 usb0x14/-12→4009停充→4051恢复
启充。无mux隔离/SPMI timeout/panic；用户未察觉新问题，不能据此关闭本bug。
本轮F1b正常使用验收不包含充电完全正常的承诺；具体证据见[F1b实测](FRAMEBUFFER-SERVICE-F1B.md)。

**0121a9采样波动补充：** 同份F2日志（SHA见上方BUG-002记录）还捕获4份USB
VERIFY(-12)，其中3次在已启充时引发step2/reasons0x1，分别3890→3899、4025→4034、
4178→4187行；之后3936/4074/4225恢复启充，符合已有BUG-004链。整份日志6次启充，
另有3次step2/reasons0x2，不能把所有停充都归因于VERIFY。末段电池完全停止更新是
BUG-002组隔离，与此处反复停/启充分别记录。本轮USB源类型未确认，不假定仍为电脑口。

**未确认：** 输入UV最初原因、共用配置/负载是否参与触发、最终源端/限流/一致性策略修复。
七个电池/SPMI/mux核心文件与0121a4逐字节一致，但不能据此排除负载或时序影响。
没有mux隔离或SPMI超时，不合并BUG-002；不归因于单条USB endpoint WARN。

**下一步与关闭条件：** A/B对照已完成，无需重复；独立排期电池输入稳定性修复，
先核对输入限流/AICL与USB动态状态/协议一致性校验的边界，不阻塞显示后续计划。
修复须走charger provider接口，区分输入保护与协议快照，不隐藏UI状态、无条件忽略-12
或穿透读写寄存器。关闭需同电脑源稳定充电、真实拔插/OV/温度保护仍正常的实机证据。


## BUG-005：driverkitd启动时因单进程内存上限被Jetsam终止

**状态：未修复；2026-11-10复核日志时登记，已有旧版本证据，不是已确认0180回归。**
用户没有察觉本轮画面/输入异常，主动要求检查隐藏问题；发现daemon终止后独立记录，
不作为F3继续测试的前置修复任务。

**证据与确认原因**

- `sweetlog-0121a11-fb-vsync-gic.bin`，SHA256
  `2ecff7f99fdcdba61676b16be307c97307327daf8c50d77ad22746d9a3b6adcc`，解码769–772行：
  `CRASH driverkitd[66] sig 9`，`reason ns 1 code 0x7: (none)`。
- 上一轮`sweetlog-0121a10-fb-irq-preflight.bin`（SHA见上方伴随记录），792–795行同样
  `driverkitd[66] sig9/ns1/code7`；0180实际GIC接管不是该现象出现的必要条件。
- 已核对0121a11实际云XNU源码`bsd/sys/reason.h:88`：OS_REASON_JETSAM=1，
  `bsd/sys/kern_memorystatus.h:290`：JETSAM_REASON_MEMORY_PERPROCESSLIMIT=7；
  `bsd/kern/kern_memorystatus.c:4252`也使用该reason创建单进程上限终止原因。
  属于按单进程内存上限终止（SIGKILL），不能仅看到CRASH或FAR就判越界访问/内核panic。

**影响与未知**

该用户态服务本次未持续正常运行；当前显示/按键/触摸/USB是内核驱动，实测仍有有效事件。
具体哪些DriverKit用户态功能受影响未核实，不能据“屏幕正常”判无影响，也不能据单进程
limit原因判整机物理内存耗尽。实际内存上限、当时footprint、限制是否配置不匹配、是否存在
异常增长均未知。launchd还记录Jetsam opt-in EINVAL，但尚未证明两者的直接因果链。

**后续处理/关闭条件**

独立排期核对用户态crash/Jetsam报告、launchd job内存限制、进程footprint与本内核的memory
limit兼容路径；不直接全局关闭Jetsam或扩大所有进程限制掩盖原因。关闭需实机证明driverkitd
可持续运行及相关服务不退化。当前只记录，不增加新一轮设备测试或阻塞显示后续步骤。
底稿与源码定义位于`work1/scratch/artifact-0121a11/`，详见[F3 GIC实测](FRAMEBUFFER-VSYNC-F3.md#10-0121a11-gic档实测父线投递通过伴随旧异常另记)。


## 维护约定

新问题追加固定编号，至少记录发现版本、现象、影响、证据、已确认项、待核实项与关闭条件。
状态按“未修复 / 修复待验证 / 已关闭”更新；提交修复不等于实机验证完成。
与已有条目同因时补充复现记录，避免在每一轮主计划中重复建立同一个任务。

**0121a10 / F3预检伴随记录：** `sweetlog-0121a10-fb-irq-preflight.bin`，SHA256
`504d8167c635b24fbc8bea4385ba1fda9eb0c0692bf2805b58d12325bcba46b3`。
id10/17有两份USBIN VERIFY(-12)（3188/3471行），此前已分别step2/reasons0x2停充；
随后step0/reasons0x1保持禁用，3238/3521行重新启充。不是两次从启充态被遥测主动停充；
用户确认无新增问题，未报告充电图标闪烁，不能称完整UI闪烁复现或BUG-004已修。
另有10条USB端点命令WARN/10次reset/2次ACM配置，不据此认定BUG-001主机枚举失败。
本轮无mux隔离/SPMI timeout，旧问题独立记录，不追加充电或BUG-002专项测试。


**0121a11 / F3真实GIC档伴随记录（2026-11-10）：** 日志SHA见BUG-005。
7条USB WARN（ep0六/ep5一）、7次bus reset，1549/2471两次ACM配置；3215行起后续5次reset
未再见ACM配置，作为BUG-001相关观察保留，缺主机枚举反馈，不据此确证枚举失败。
id10/18 USBIN VERIFY(-12)（3202/3737行）仍出现；3109/3643先因reasons0x2无输入禁充，
3210/3745为step0/reasons0x1保持禁用，3252/3790重新启充；不是两次-12直接从启充态主动
停充，不称完整BUG-004图标闪烁复现或已修复。用户明确未察觉异常；37样本/36refresh均
healthy1，无mux隔离/poison/SPMI timeout/panic，不增BUG-002专项测试。


**0121a11 / RD_PTR计帧档伴随记录（2026-11-10）：**
`sweetlog-0121a11-fb-vsync-rdptr.bin`，SHA256
`6b1727bbe355831f7355658ef41a9da2191f2854985da98992aee6a87baf5a5f`。
无mux隔离/poison/SPMI timeout/panic；61样本/60refresh healthy1，用户确认无新增问题。
USB两次reset均配置ACM，3端点WARN，VERIFY(-12)本轮0；不能据此关闭BUG-001/004。
787–790行driverkitd仍sig9/ns1/code7，BUG-005未修复。另61份gauge均charging0，电流-132..0mA；
只见启动一次ENABLE成功，用户确认接电脑USB；不据healthy1/百分比81→82宣称真实充电。
这条观察与VERIFY导致反复停/启充有区别，当前不合并定因或判MDSS引入；记录后继续显示F3。

**0121a11 / 完整硬件vsync档伴随记录（2026-11-10）：**
`sweetlog-0121a11-fb-vsync-hardware.bin`，SHA256
`9839ade3d47d58ee5ca2396ad73f77729c4d66302a5013b127e77f0dcae06145`。
用户未发现异常，F3正常使用路径通过；无mux隔离/poison/SPMI timeout/panic，不追加BUG-002专项测试。
USB两次reset/两次ACM配置、3端点WARN、USBIN VERIFY(-12)为0，BUG-001/004仍未关闭。
785–788行driverkitd仍sig9/ns1/code7，BUG-005未修。52样本/51refresh healthy1，但全部gauge
charging0、电流-132..0mA，只见启动ENABLE一次；本档供电来源未单独确认，不据healthy1
宣称充电成功，不沿用上一档供电来源或判MDSS因果。采样健康与实际充电状态分别记录。
详见[F3完整档](FRAMEBUFFER-VSYNC-F3.md#12-0121a11完整硬件档f3正常使用路径验收通过)。

**0121a11 / F4扫描池预检伴随记录（2026-11-10）：**
`sweetlog-0121a11-fb-scanout-preflight.bin`，SHA256
`8cc34d8a15178179031ef8f155e348ce84d3d06649a08d63cb5bb5675ddd20cc`。
用户确认画面/亮度/输入及手动唤醒无新增问题。无mux隔离/poison/SPMI timeout/panic，
不追加BUG-002专项测试。USB两次reset均配置ACM、三条端点WARN、VERIFY(-12)为0；
BUG-001/004未关闭。780–783行driverkitd仍sig9/ns1/code7，BUG-005仍存在。
47份gauge均charging0、电流-132..0mA、一次启动ENABLE；46次refresh全healthy1，
供电来源本轮未单独确认，不证明真实充电或归因显示。CB2原始FSR0x400不命中LG已知故障位，
作为F4配置解释项保留，不据此新增已定因DMA故障。详见[F4实测](FRAMEBUFFER-SCANOUT-F4.md#9-0121a11扫描池预检实测首段运行通过新dma尚未验证)。

## BUG-006：console ring提前发布长度，实时日志偶发零字节

2026-11-15补充a39：USB采集成功，566638bytes/6635行/0NUL，从启动中段至SYSTEM_OFF；host记录Reading ttyACM0及后续断开/等待，无时间戳。未找到a39持久日志，未作双路对照；本次可采集不确定a38未采到日志的根因，0NUL也不证明ring竞态修复。用户“感觉无异常”未逐项确认BUG-007/008/009消失，四项状态保持。详见[a39实机审计](PANEL-D1-0121A39.md)。

2026-11-15补充a38：本轮USB live为空、host仅“等待/dev/ttyACM0”，持久日志ACM配置成功但只有host关闭端口，无打开记录。属于本轮未采到USB内容的现象，原因未确定，不与ring提前发布竞态合并归因。持久有效区573401bytes/6649行、0NUL，无双路对照；BUG-006保持。详见[a38实机审计](PANEL-D1-0121A38.md)。用户仅主观“感觉无异常”，也不据此关闭BUG-007/008/009。

2026-11-14，a33显示验证时发现。USB `logs/live-0121a33-abi608-panel-pipeline.txt:4196`含16个NUL，持久解码`scratch/artifact-0121a33/persistent-log.txt:4478`对应整行完整；USB继续记录packet-done、两次ON complete和最终SYSTEM_OFF。a32 pipeline1也有单行16NUL。原文件SHA和逐行对应见[a33实机审计](PANEL-D1-0121A33.md)。
源码证据：实际a33 `bsd/dev/sweet_ufs.c:712`的`os_atomic_add_orig(&sweet_log_total, size, relaxed)`先预留并公开长度，再在714写ring；729–735的`sweet_log_copy`用该长度读取。并发读者可能在填充完成前读到旧字节/零值。USB读取较及时，持久线程默认10秒后读取，因此两者出现不同内容与此竞态相容，但没有本次调度跟踪，不能唯一归因或排除USB DMA/传输等其他来源。UFS消费者也使用同一total，并非天然不受此风险影响。
需要独立修复范围：为任意console上下文及多CPU写者区分预留与已提交字节，保证读者只读完整数据，同时保持不阻塞的约束；仅换release/acquire不能修复先发布后填充。关闭需验证并发发布与wrap/丢失策略、USB/持久两个消费者及实机字节一致性。本轮仅登记，不修改驱动、不作为显示主线的新前置。
终端没有输出则另有明确原因：采集命令stdout重定向/dev/null、stderr重定向host文件；它与ring字节完整性问题是两件事。

2026-11-14补充a36：USB共3NUL，7007行资源诊断之间1个、7638行AKS前缀2个；后续六包色彩及ON完成、SYSTEM_OFF仍可读。本轮未找到持久文件，不能逐字节对照或唯一归因。原始文件SHA `638f74ede8fe1d2f725bbb8bede1d0c76d915c2821d8739e1722a9c05b779cc8`，证据见[a36实机](PANEL-D1-0121A36.md)与scratch/artifact-0121a36/wake-log-review.json；未修复，不因显示普通功能通过关闭。

2026-11-14补充a37：USB0NUL，但启动2–101行与103–202行有100行重复文本；未查明是否采集重连重放，不能归因同一ring竞态。本轮缺持久对照，BUG-006保持未修。

## BUG-007：唤醒先显示息屏前画面，再切换锁屏（暂缓）

2026-11-14补充a37：用户明确报告本轮没有出现旧画面闪现，记为**本轮未复现**。USB五轮完整唤醒不能量化视觉复现次数；本批0227未针对锁屏像素就绪修复，ESC0时序变化也不能单凭本轮观察证明消除根因。继续保留、后续版本观察，暂缓要求不变。

2026-11-14补充a36：用户反馈“我感觉没问题”，但未明确确认本问题不再出现，也未实施针对性修复或视觉时序取证；继续暂缓，不据此关闭。a36四轮硬件恢复完成的证据见[a36实机](PANEL-D1-0121A36.md)。以下保留首次报告与假设。

2026-11-14，用户测试0121a35/0225、ABI608 mode7后报告：“当息屏后点亮屏幕起时会首先显示息屏前的画面，然后瞬间切换到锁屏页面”。同时确认亮度基本正常，滑动亮度条会改变屏幕亮度。用户明确要求先记录、以后有时间再修；本轮仅留证，不修改唤醒或提交路径，不作为D09的新前置。与BUG-003插电后缺锁屏时间分开记录。

复现版本和镜像/内核SHA见[a35实机记录](PANEL-D1-0121A35.md)。原始证据为 `logs/sweetlog-0121a35-abi608-panel-pipeline.bin`，SHA256 `dda873da25c51f3082c9ec3e6a41f6627e203822c8cbfb9a75154d8f9340c31f`；用户原话及审计保存在 `scratch/artifact-0121a35/wake-user-input.json`、`wake-log-review.json`。本轮USB采集未开启，不是USB故障证据。

持久日志确认两轮ON完成，generation1→2→3；每轮首帧→HS亮度真实完成→同generation重启→触摸/ON完成，后续有输入和CPU呈现。**硬件fresh PP_DONE/RD_PTR证明完成了新的传输，不证明像素内容已经更新为锁屏。** 没有视频、像素快照或精确持续时间；用户未给出视觉问题的复现次数，不能直接按两次ON计为两次视觉复现，也不能判断是否由0225引入。

待验证方向：a35实际 `SweetMDSSPipeline.inc:90` 重用 `fHardwarePool->physical(0)`，日志2508/4864/5540的扫描源均为A=`0xc3b68000`；保留的A内容可能先被扫描，随后用户态锁屏提交才更新画面。**这是源码与现象相容的假设，不是已确认根因**，同一物理地址不证明当时像素内容。修复安排后再对齐ON、首次可见画面及用户态提交时间，区分扫描缓冲/面板保留内容与锁屏时序；不得仅通过放宽新帧、IRQ或亮度完成判据掩盖问题。关闭时需验证唤醒不再闪现旧画面，亮度恢复、触摸和持续刷新保持正常。

## BUG-008：首次进入桌面时亮度滑条与面板实际亮度不匹配

2026-11-14，a37/mode7用户报告：刚进入桌面的控制中心亮度滑条不匹配实际屏幕亮度，手动滑动后恢复一致，之后息屏/唤醒仍一致。未给出首次滑条的精确位置、实际亮度数值或是否每次冷启动复现。状态：**未修复；确认驱动初始化发布缺口，完整UI因果待验证**。

本产物 `scratch/artifact-0121a37/actual/xnu/iokit/Kernel/arm/SweetFramebuffer.cpp:414` 将未知亮度置为 `SWEET_BL_MAX+1`（4096）；386行 `publish()` 把值限制到4095，428行在注册服务前发布。这样尚未读到或写入真实亮度就报告了最大值。实际面板保留启动亮度，其数值未知；517–518行在亮度写入成功后才更新并发布真实写入值。这是明确的初始状态契约缺口，与“拖动后正常”相容，但控制中心是否采用该值/何时订阅更新尚无取证，不能把静态缺口当作完整UI因果证明。a36/a37该文件逐字节一致，不能归为0227新增回归。

USB2927/3021–3024行有5次不含数值brightness的设置；3914–3957行出现35次CoreBrightness请求3997→2704及8条DCS rc0。未打印键名，5次设置可能是其他属性，不能直接称丢掉亮度请求。两类日志共用40条预算，后续日志停止不代表调光停止。五轮唤醒的HS亮度与后续用户反馈正常，仅说明已有目标后的路径可用。

后续修复需明确首次亮度来源（可信启动交接、可用的面板读回或上层真实目标）及发布/通知契约，避免将未知状态冒充最大值；不能只把默认数值改成另一个猜测值。验收首次开机不拖动时UI与实际一致，随后调光和多轮唤醒保持一致。纳入显示首次接管欠项，本轮只登记与分析。

## BUG-009：音量按键指示与控制中心音量滑条不一致

2026-11-14，a37用户报告刚进入桌面后，两处音量显示不一致。用户未确认实际音频输出，也未明确音量在拖动或唤醒后是否一致；亮度的恢复反馈不得延伸为音量恢复。状态：**未修复；具体音量类别/路由及UI状态来源待核实**。

USB4084/4090、4181/4187及8971/8976行有音量减0xea按下/松开，4173/4179和9049/9054行有音量加0xe9；确认按键HID输入送达，不证明UI显示值或音频实际音量。铃声/媒体类别不同、路由不同或启动缓存/通知缺失都只是可能方向，没有证据认定是同一类别的同步故障，也没有证据认定与BUG-008同因。

后续先在明确同一媒体/音频路由下对照两处状态、按键及拖动前后读值，再决定修复层次。与ESC0和显示主线分开登记，本轮没有改变按键或音频行为。

BUG-008/009原话、源码SHA与日志证据见[a37实机记录](PANEL-D1-0121A37.md)和 `scratch/artifact-0121a37/wake-user-input.json`、`startup-ui-review.json`。

## BUG-010：触摸中断在共享控制器上重入自旋锁导致 panic

2026-11-18，0121b11–b14 上每次触摸中断后都 panic
`hwlock: thread ... is trying to lock ... recursively`。b14 把递归方
地址写进日志：`caller 0xfffffe0007a3aa9c` 反汇编落在
`__ZN27IOSharedInterruptController16disableInterruptEP9IOServicei + 0x4c`，
即 `IOSimpleLockLockDisableInterrupt(controllerLock)` 的 `lck_spin_lock`
返回地址。同一线程已经持有 `controllerLock`，因此是重入，而不是别的锁。
状态：**代码已修复（3018be8）；b15 实机待验**。

> 0121b15 baseline 首次实机启动**不能**作为本条验收：那次镜像的设备树没有
> `panel-touch` 节点（见 BUG-011），`SweetTouchPanel` 根本没 start，
> 触摸在 20 s 后报 `setup failed; touch disabled`，走的不是本条路径。
> 验收要用 `boot-16k-0121b15r2-*`（内核同 b15，设备树同 b14）。

因果链：`handleInterrupt()` 先分派向量、再在 `IOSimpleLockLock(controllerLock)`
下比较 `vectorsEnabled != vectorsRegistered`。触摸上半部调用
`IOService::disableInterrupt(0)` 后 `vectorsEnabled` 减一，
`registerInterrupt()` 又把控制器自己写进 nub 的 `interruptSources`，于是
收尾的 `nub->disableInterrupt(0)` 回到同一个 `IOSharedInterruptController`，
其 `disableInterrupt` 第一步就取 `controllerLock`——同线程重入，panic。
所以只要上半部软关一次向量，收尾块必然重入；这与 TLMM pad 代理无关
（b11 里完全没有 pad 中断代码的内核同样 panic），也与创建者是谁无关。

修复分两层，互不依赖：

- 触摸专用线（`sweettouchpanel=2`，INTID 240 只属于这个 nub）由 C 侧
  守位：`sweet_touch_irq_own_line()` 之后，`ts_irq_mask()`/`ts_irq_unmask()`
  直接写 `GICD_ICENABLER`/`GICD_ISENABLER`——与 provider 写的是同一个
  寄存器，但不取锁、不改 `vectorsEnabled`，收尾块因此不再触发。facade 在
  `ts_irq_arm()` 里仍调用一次 `enableInterrupt(0)`，共享控制器才会开始投递；
  `stop()`/`free()` 用 `sweet_touch_irq_release_line()` 交还。开关中断都在
  线程或中断上下文完成，没有锁。
- 上游 `handleInterrupt()` 把 `nub->disableInterrupt(0)` 挪出
  `controllerLock` 范围（`controllerDisabled` 仍在锁内记账）。即使别的向量
  在同一共享控制器上被软关，也不会再重入。TLMM pad 路径不改：它的
  mask 本来就不取锁。

单测：`tools/tests/test-mh2lm-panel-touch.py` 断言守位后上半部走
distributor、不调用 provider 钩子；交还后钩子恢复调用。
`test-mh2lm-display-service.py` 的桩补上两个新导出。CI marker 151/151，
tlmm/panel/display 三套全绿。b14 内核早于本修复，不能用来验证。

验收：`sweettouchpanel=2` 下 20 s 后第一次触摸不再 panic，日志出现逐次
`SWEET TOUCH IRQ: hit`；`sweettouchpanel=3` pad 路径同时复测。

## BUG-011：b15 镜像嵌入了未派生的基础 ADT，面板/触摸节点缺失

0121b15 baseline 镜像进桌面后卡死。日志里没有 panic，也没有一条
`SWEET MDSS`、`SWEET MDSS DSI`、`SWEET PANEL PINS`、`SWEET TOUCH PANEL`
行；20 s 后触摸起来时只有
`[ERROR] SWEET TOUCH IRQ: setup failed; touch disabled`，
显示侧末尾是
`SWEET FB PANEL: coordinated off=1 has no display backend; refusing`
→ `lifecycle admission failed rc=0xe00002d8; pixels frozen`
→ 下一次 `coordinated off=0 refused: fault=1 stopped=0`。

- 内核无关证据：镜像 ramdisk 里的 `Payloads/kernel.macho` 与
  `scratch/artifact-0121b15/kernel.development.mh2lm` 逐字节一致
  （sha256 `e822fae6…`），修复符号 `_sweet_touch_irq_own_line` 在位。
- 设备树证据：该镜像的 `Payloads/kernel.macho.adt` sha256
  `a4c2dafd…`、21172 字节，`strings` 里查不到 `sweet,mdss`、
  `sweet,panel-pins`、`sweet,touch-panel`；而 0121b12/b13/b14 三个版本的
  镜像全是 `a9e4f371…`、23140 字节，四类节点齐全。
- 根因：打包脚本直接 `mcopy` 了 `out-bs/adt-16k-3g.adt`。那是**审计基线**
  （只有 `lge,mh2lm` 根节点），派生树要由
  `tools/mk-mh2lm-mdss-adt.py --panel-identity --panel-pins
  --panel-pipeline --panel-touch --rpmh-irq` 生成。基线缺节点时不会报错，
  UniXNU 照常启动：MDSS/DSI 不匹配、`panel-pins` 与 `panel-touch` 不存在，
  `SweetTouchPanel` 从未 start（所以日志里没有
  `GIC source registered on the ADT nub`），framebuffer 退回 ABL 预置像素，
  等第一次 coordinated off 时没有后端接管，画面冻结。
- 修复：`out-bs/mk16k-0121b15.sh` 现场派生设备树，检查四个节点，
  并断言 sha256 等于 `a9e4f371…`（b12–b14 的参考值）；不满足就拒绝打包。
  重新打出的 `boot-16k-0121b15r2-*` 镜像内核与 b15 一致、设备树与 b14
  参考一致。
- 附带结论：UniXNU 真正加载的是 ramdisk 里的
  `EFI/UniXNU/Payloads/kernel.macho`（以及配套 `.adt`）；Android boot 镜像
  的 kernel 槽不是内核，但它**不是无用填充**：那是 BootShim 加 Mu UEFI
  固件卷的 gzip 流（解压 3145840 字节，含 `_FVH`），刷镜像就等于换固件。
  详见 BUG-012。

## BUG-012：r2 镜像把固件槽换成了旧 blob，DarwinBoot 面板选择链整体失效

`0121b15r2 baseline` 进桌面但显示停在 ABL 预置画面，触摸不工作，按电源键
卡住。日志（`logs/sweetlog-0121b15-2.txt`）关键两行：

```
[INFO] SWEET PANEL: ABL selection source=0 profile=0; not a physical DDIC ID
[INFO] SWEET TOUCH IRQ: software-pending probe hits=0 clear=1 pending=0 active=0
```

随后是 `profile lifecycle requires live-ABL profile and pins2-or-3; refused
before side effects`、`setup failed; touch disabled`，没有 pipeline/lineage/
DSI/lifecycle，也没有任何 panic（BUG-010 的递归修复仍成立）。

- 排除设备树内容：r2 镜像与 b14 镜像的 `Payloads/kernel.macho.adt`
  逐字节相同（`cmp` 干净，都是 `a9e4f371…`、23140 字节）；
  `/tmp/slottest/t` 用真实的 `panel_handoff.c` 跑
  `mh2lm_panel_adt_has_slot()`，两份都是 1，审计基线是 0。
- 排除 DarwinBoot 顺序：`DarwinBoot.c` 第 609 行从 ramdisk 读 `.adt` 到
  pool，第 618 行 `PopulatePanelSelection(Tree,TreeSize)` 改的就是这块缓冲，
  第 697 行 `CopyMem` 把它写进 `Args->DeviceTree`。同样的树、同样的顺序在
  b12/b13/b14 上都能得到 `source=2 profile=4`。
- 根因：**Android boot 镜像的 kernel 槽是 BootShim + Mu UEFI 固件卷**，刷
  镜像同时刷固件。b12–b14 三个镜像该槽都是 ABI608 固件
  `27e7a1d1a3f9421af18d02f216e4e7d651137d42f2955be775f9142f118ea480`
  （1987136 字节）；`mk16k-0121b15.sh` 却写了
  `out-bs/kernel-32m.blob`——`80b40a0f…`、2111336 字节、2026-10-31 的旧
  固件，比 DarwinBoot 面板选择钩子（`boot-support/0001-mh2lm-darwinboot-
  panel-selection.patch`）还早。旧固件的 DarwinBoot 仍然读 ADT、仍然把
  `sweet,panel-identity` 交给内核，但从不填 96 字节记录，内核看到全零 →
  `mh2lm_panel_source_status()` 返回 `MH_PANEL_UNFILLED`（0）。
- 为什么以前的镜像没暴露：`27e7a1d1…` 从 0121a14 起就在用，脚本注释却写着
  「kernel 槽是过期 Mu blob，不是真正运行的东西」，于是把固件当填充物替换
  掉了。
- 二进制证据：固件 blob 解压后是 3145728 字节的 FV，内部两个 FFS 文件——
  `9AFFB503-…` DXE 驱动（a14 57272 字节 / 32m 69560 字节）与
  `9E21FD93-…` 嵌套固件卷（962557 / 1082849 字节，LZMA 压缩）。
  解出嵌套卷后，a14 blob 里 `MHPANEL1` 出现 1 次（正是
  `boot-support/panel-handoff/panel_identity.h` 写的记录头），
  `kernel-32m.blob` 里 `MHPANEL1` 出现 0 次——补丁根本不在旧固件里。
- 修复：`out-bs/mk16k-0121b15r3.sh` 固定
  `FW_BLOB=out-bs/panel-uefi-0121a14-bootargs608/kernel-panel.blob`，断言
  sha256 等于 `27e7a1d1…`，并用新工具
  `out-bs/check-firmware-panel-hook.py`（解析 FV/FFS/LZMA 嵌套卷、找
  `MHPANEL1`）把「钩子在不在」当作比 sha 更本质的门槛；out-bs 下四个候选
  blob 里只有 a14 与 0201-final 通过。
  `boot-16k-0121b15r3-{baseline,gpioirq}-panel-pipeline.img` 分别为
  `b9c9ec11…`、`2f79ef12…`，1987136 字节固件槽、`a9e4f371…` 设备树、
  `e822fae6…` 内核、605 字节 boot 参数（`sweettouchpanel=2`/`=3`），与
  b14 镜像只差内核。
- 验收：`SWEET PANEL: ABL selection source=2 profile=4`、
  `SWEET MDSS PIPELINE: mode7 …`、`SWEET PANEL LINEAGE`、
  `lifecycle mode=7 …`。触摸探针（`hits=?`）与电源键随本轮一起复测；固件
  恢复后若仍 `hits=0`，才按内核侧向量 240 的分发/屏蔽状态继续查。
- 结论：任何「只换内核」的镜像都必须保留固件槽里的正确 blob；反过来说，
  固件更新也要以新 blob 的形式随 boot 镜像一起进。

## BUG-013：触摸探针只写了 distributor，控制器始终软关；随后 30 s 超时冻结整个面板

`0121b15r3 baseline` 刷入后屏幕停在启动日志画面，系统本身已经走到
SpringBoard（日志里有 `exec InCallService`、`SWEET AKS: SpringBoard sel=27`
和 124 次 `SWEET FB PERF` 拷贝），所以「卡在日志页」不是内核挂死，而是
**画面从未被接管**。真正的失败链在日志里只有四行：

```
[INFO] SWEET FB HANDOFF: FAILED provider rc=0 state=4 hardware-reachable=0
[ERROR] SWEET PANEL: deadline token=1 operation=1 phase=1 command=0 completed=0/0
[ERROR] SWEET PANEL: token=1 failed rc=0xe00002d6 touch worker startup deadline
[ERROR] SWEET FB PANEL: lifecycle admission failed rc=0xe00002d8; pixels frozen
```

- 显示侧：`SWEET PANEL: ABL selection source=2 profile=4`、
  `lifecycle mode=7`、`SWEET MDSS PIPELINE: mode7 … rebuild enabled`、
  `SWEET FB HANDOFF: F4 v2 accepted; awaiting provider transfer` 全部出现，
  说明固件与设备树这次都是对的（BUG-012 已修）。
- 首次扫描接管走的是 `beginLifecycle(SweetPanelTakeover)`，它必须先向
  touch worker 要一个 quiesce token；worker 20 s 后启动，30 s 内没上线就
  `touch worker startup deadline` → 生命周期 Fault →
  `scanoutStatusAction` 把状态报成 `SweetScanoutFailed=4` →
  `scanoutStep` 收到 `rc=0 state=4 hardware-reachable=0` →
  `fOwnScanoutFailed=1`，`SWEET FB PERF: own-active=0 cpu-presents=0`，
  之后每次 `coordinated off` 都会被 `fault=1` 拒掉。
- 触摸侧：`SWEET TOUCH: TouchComm ready …` 之后紧跟
  `SWEET TOUCH IRQ: software-pending probe hits=0 clear=1 pending=0 active=0`
  → `SWEET TOUCH IRQ: setup failed; touch disabled`。worker 因此从未
  `ts_panel_live=1`。
- 根因（b12 起的回归）：b11 的探针走
  `ts_irq_unmask_fn` → `IOService::enableInterrupt(0)` →
  `IOSharedInterruptController::enableInterrupt`，它清掉
  `vector->interruptDisabledSoft`；b12 引入「独占这条线」后
  `ts_irq_unmask()` 改成只写 `GICD_ISENABLER`，而
  `IOSharedInterruptController::registerInterrupt` 明确把新向量置为
  **软关**（`vector->interruptDisabledSoft = 1`）。于是 distributor 位是开的、
  软件位是关的，`GenericInterruptController::dispatch()` 在
  `vector->interruptDisabledSoft` 分支里直接 mask 并返回，**不调用
  `sweet_touch_irq_action`**，探针永远 hits=0。
  b11 是最后一个探针 `hits=1` 的版本；b13-3 连探针日志都没有，b14 没跑到
  20 s，b15-2/b15-3 是 hits=0。
- 修复一（根因）：`sweet_touch_tcm.c` 新增
  `ts_irq_enable_through_owner()`——探针与 `ts_irq_arm()` 都先经
  provider 钩子 enable 一次（清软关位），再写 raw distributor。
  `enableInterrupt` 对已使能向量是幂等空操作，所以重复调用不改变计数。
- 修复二（止血）：`SweetMDSS::takeoverAdmitsWithoutTouch()` 只在
  **首次 takeover** 且 touch worker 已发布 `SWEET_TOUCH_FAILED`
  （`SweetTouchPanel::copyWorkerFailed()`，读
  `sweet_touch_panel_snapshot(session,0,·)`）时放行，日志写明
  `takeover continues without a touch fence`；`touchQuiesced` 保持 false
  ——它是栅栏证据，没有栅栏就不能置位。DisplayOff/DisplayOn 仍必须拿真
  token，一个字都没放宽。
- 探针日志新增 `pending-after=%u`：读在清 `ICPENDR` 之前。仍 pending
  表示「distributor 收了，但没人处理」（dispatch 拒绝），与「线没送来」
  是两种完全不同的故障，省掉下一次盲猜。
- 单测：`test-mh2lm-panel-lifecycle.py` 新增
  `tcFixtureFail()`（照 worker 退出路径：清 available 并 publish FAILED）
  驱动「worker 上线前失败 → takeover 不带栅栏继续，scanout 到 Active」；
  worker 只是慢的旧用例仍要求 `kIOReturnTimeout`。
  `pending-after` 字段由 `test-mh2lm-panel-touch.py` 的探针用例覆盖。
- 验收：`SWEET TOUCH IRQ: software-pending probe hits=1 clear=1
  pending-after=0`、`armed gpio=122 intid=240`、`SWEET PANEL: touch worker
  ready; takeover quiesce token=…`、`SWEET FB HANDOFF: active A=…`、
  `SWEET FB PERF: own-active=1`。

## BUG-014：mode 3 把 summary SPI 当成自己的线，接管一被拒就整块面板冻结

`0121b16 gpioirq`（`sweettouchpanel=3`）进不了桌面。面板准入其实全过了
（`ABL selection source=2 profile=4`、`lifecycle mode=7`、
`ATTENTION pad gpio122 delegated to the TLMM summary line; no GIC source on
the nub`），触摸探针这次也是 `hits=1 clear=1 pending-after=0`、`armed
gpio=122 intid=240`。断在接管那一步：

```
[ERROR] SWEET PANEL: token=1 failed rc=0xe00002e2 touch startup quiesce refused
[ERROR] SWEET FB HANDOFF: FAILED provider rc=0 state=4 hardware-reachable=0; pixels frozen
```

`0xe00002e2` = `kIOReturnNotPermitted`，来自
`SweetTouchPanel::action()` 里一句写死的
`if (s->fMode!=2) return kIOReturnNotPermitted;`。mode 3 的定义是「mode 2
加派生的 pad 中断」，`sweetTouchPanelNative()` 在别处都接受 2 和 3，只有
这一处把 3 当成「只绑定」——于是 quiesce/resume 全被拒，接管失败，面板
Fault。基线（mode 2）同一条路径正常，所以只在 gpioirq 暴露。

修掉端口闸之后暴露第二处：`ts_panel_mask()` 的排空判据要求
`GICD_ISENABLER` 自己的位清零。mode 3 里这条 SPI 归 TLMM 控制器，是**多个
pad 共用的 summary 线**，关掉它会掐掉别的 pad——正确的「我这条线静了」的
证据是 pad 的 `TS_INTR_CFG.ENABLE` 已清零（读回已校验）。

- 修复一：`if (!sweetTouchPanelNative(s->fMode)) return kIOReturnNotPermitted;`
  —— mode 1 仍然只做元数据，mode 2/3 都允许 worker 操作。
- 修复二：`sweet_touch_irq_delegate_line(1)`（facade 在 mode 3 分支里调用，
  stop/free 清 0）。worker 侧因此在
  ① `ts_panel_mask()` 排空时不再要求 summary 位清零；
  ② resume 前置条件同样放宽；
  ③ resume 时**不清**共享线的 `ICPENDR`（那会吞掉别的 pad 的挂起中断，
  本 pad 的挂起由 `ts_irq_arm()` 的 pad status ack 负责）。
- 单测：`test-mh2lm-panel-touch.py` 在原有的 mode 3 委托用例后加一组
  「mode 3 quiesce → identify → resume → ready」，先红后绿；
  mode 1 的 `kIOReturnNotPermitted` 断言保留不变。
  `test-mh2lm-display-service.py` 的桩补上 `sweet_touch_irq_delegate_line`。
- 附带结论：这条路正是 P2' 的方向——触摸只拥有 ATTN pad，summary SPI 归
  `TLMMGPIOController`。剩下的手工 `TS_INTR_CFG` 读写改由句柄承担，见 BUG-016。

## BUG-015：mode 3 把 pad 的「有数据」证据提前消掉，丢包后触点卡在按下状态

`0121b17 gpioirq` 能进桌面、触摸能工作，但「进桌面或亮屏后正常一两次触摸
就失灵」，而且滑动明显变卡。日志 `logs/sweetlog-0121b17.txt` 里没有
`FAILED`、没有 `empty`、`hits` 一路涨到 399、`reports` 到 451，最后一条
HID 是 `touch 0 down at 310,213` **没有配对的 up**——触点一直按着，UI 之后
的所有触摸都被当成同一按下处理，表现就是“死了”。

- 触发条件：mode 2 下判据是 `attn`（实时引脚）为低；worker 被唤醒要经过
  调度，等它跑起来时控制器可能已经把 ATTENTION 拉高（一两个包就拉高是
  正常的），于是 `if (attn)` 整段被跳过，**包没读就被 ack 掉了**。
- 为什么 mode 3 更严重：`TLMMGPIOController::dispatchSummary()` 在调用
  handler **之前**就把 pad 的 `INTR_STATUS` ack 掉了（原注释说“让 level
  pad 通过第二次 dispatch 重新武装”）。于是进入 handler 时，mode 2 里还能
  靠 status 锁存保住的那点证据也没了，worker 只剩“实时引脚”一个判据；
  一次丢包 = 一次 up 丢失 = 触点永久按下。mode 2 稍好是因为 status 锁存还
  在，但同一条竞态一样存在。
- 修复一（TLMM，所有权归位）：`dispatchSummary()` 不再先 ack。先调用
  handler；如果该 pad 在此刻被 client 置了掩码（“deferred”，worker 还没
  读完），**保留 status 不动**——那是“有包待读”的唯一证据；只有 handler
  没有留下任何 claim 时，控制器才替它 ack。另外，client-masked 的 pad
  直接跳过，一个包不会让 handler 跑第二次。
- 修复二（worker，判据换成锁存）：`pending = attn || pinStatus != 0`，
  循环尾也用「引脚低 **或** status 置位」作为继续排空的判据，并在每轮
  末尾统一 ack（否则一个没人清的锁存位会把循环转死）。
- 诊断：counters 行新增 `late=`，统计「被唤醒时引脚已高、但锁存位还在」
  的次数——正是以前会丢包的那一类。下一次日志能直接说明修复是否在救场。
- 单测：`test-mh2lm-tlmm-gpio.py` 的 deferred 用例改为断言 pad status
  在 dispatch 后仍然保留、并且由 client 自己 ack；新增「从未 resume 的
  pad 即使 status 置位也不派发」。`panel-touch`/`display-service`/
  `panel-lifecycle` 全绿，CI marker 151/151。

## BUG-016：同一个 summary 位有两个写入者，线会被永久关掉；中断入口改为句柄

`0121b18 gpioirq`：一两次触摸后彻底无反应。b18 的日志（`late=0`、`16 down /
16 up` 配对）说明丢包那半修好了，剩下的是一次**永久性**的线失效：

- 计数停在 `hits=400`，之后 1400 行日志里 worker 再没打印过 counters，也再没
  被唤醒——不是“读不到包”，是**中断不再到达**；
- 面板/管线仍在跑（`own-active=1`、`cpu-presents` 增长），所以不是显示侧。

根因是所有权分裂。`TLMMGPIOController::setSummaryMasked()` 用
`fIrqProvider->enable/disableInterrupt(0)` 记账，而 worker 的
`sweet_touch_irq()` 在上半部重入分支里直接写 `GICD_ICENABLER`。两次写入同一个
位、只有一方记账：TLMM 以为线是开着的（`fIrqMasked == false`），于是 worker
解屏蔽时的 `setSummaryMasked(false)` 变成空操作，raw 写下的那一位再也没人打开。
另外每个触摸包都要经过 provider 两趟（`disableInterrupt`/`enableInterrupt` +
`ts_gic_wait()` 的 RWP 轮询），这既是延迟来源，也把上面那个竞态的窗口撑大了。

修复（一个所有者一个寄存器）：

- **summary 线归控制器**：`maskSummaryLine()`/`unmaskSummaryLine()` 直接写
  `GICD_ICENABLER/ISENABLER` 的 INTID 240 位（`ml_io_map_unmappable(0x17a00000)`，
  映射失败时回退到 provider，日志会写明 fallback）。`claimSummary()` 只经
  provider `enableInterrupt(0)` 一次（清掉控制器的软关位，这是 BUG-013 的教训），
  之后线的开合全由 distributor 位决定——每个包从“2 次 provider 往返”变成
  “2 次寄存器写”。
- **pad 归句柄**：`AGPIO::setInterrupt()/disableInterrupt()/maskInterrupt()/
  resumeInterrupt()/ackInterrupt()`，`maskInterrupt()` 只清本 pad 的
  `INTR_CFG.ENABLE`（共享 summary 因此对这一个 pad 退让，status 锁存留给
  owner 读），`resumeInterrupt()` 先 ack 陈旧锁存再置位。`requestPinIRQ()` 现在
  只接受**持有该 pad 的句柄**，否则 `kIOReturnNotPermitted`——
  `tlmm_gpio_request_irq/free_irq/irq_mask/irq_resume/irq_claimed` 五个 C
  入口全部删除，接口规则从“约定”变成类型约束。
- **worker 不再写共享位**：`ts_irq_ack_pad()` 走 `ts_irq_ack_fn` 句柄钩子，
  `sweet_touch_irq()` 在 delegated 模式不再写 `ICENABLER`。
- 单测：`test-mh2lm-tlmm-gpio.py` 的 pad 中断用例整体改为句柄模型，并断言
  “provider 只在 claim 时 enable 一次（`enableCount==1 && disableCount==0`）”、
  “deferred pad 的 status 留给 client”、“未 arm 的 pad 不派发”；
  `test-mh2lm-display-service.py` 的桩把 AGPIO 中断方法补齐（panel-touch 复用
  同一 prelude）。tlmm-gpio / panel-touch / display-service / display-core /
  panel-lifecycle / supply / parking / combined-suspend / link-power-cycle /
  command-* / link-lp-clock 全绿，CI marker 151/151。
  `panel-profile-lifecycle` 仍红，但那是既有问题（display-off 阶段
  `SWEET MDSS SCANOUT: FAILED resource participant lost`，与本次改动无关，
  已用退回到 `61fbf17` 的源码复测确认）。
- 附带修掉一个只在测试里暴露的初始化缺陷：`fGicd` 未在 `start()` 清零，
  栈上构造的控制器会读到一个野生指针（内核里 `init()` 会清零，所以只在
  fixture 崩溃）。

## BUG-017：设备内存写没有 dsb，读回是旧值；接管绕过触摸后又被 MDP 准入拦住

`0121b21 gpioirq` 没进桌面。两个独立的错都在这一版暴露：

**一、线“没使能”，其实是一次旧读。** 日志：

```
[INFO] SWEET TLMM: summary INTID 240 claimed for 0 pads; provider enabled once, the distributor bit is ours (mapped)
[ERROR] SWEET TLMM: summary INTID 240 did not enable (ISENABLER=0); pad interrupts stay off
[ERROR] SWEET TOUCH IRQ: GIC probe enable failed
```

关键的不对称：claim 时 raw 写的 **ICENABLER 生效了**（否则…线上还是 provider 开着的，读回该是 1），
而 resume 时紧接着读回的 ISENABLER 是 0。同一次开机里同一个地址，
一次“等了很久再读”是对的、一次“写完立刻读”是 0——这不是映射错，是
**posted write 加立即 load**：`VM_WIMG_IO` 不是 strongly-ordered，store 还在写缓冲里，
随后的 load 就返回了旧值。`tlmmWrite32()` 本来带 `dsb osh`，但我为了在 fixture 里
模拟 W1S 语义用了裸指针 `|=`/`&=`，把屏障丢了。

- 修：新增 `gicdWrite()/gicdRead()`（`dmb oshst` → store → `dsb osh` / load → `dmb oshld`），
  两个寄存器都用它们；pad 的 `INTR_CFG.ENABLE` 开关也从裸指针改成
  `tlmmWrite32()/tlmmRead32()`——worker 在 resume 后立刻读回这一位，同样的坑。
- 附带：读回失败仍然打 ERROR（这是唯一能“点名”线死掉的地方），但现在它是真的。

**二、绕过触摸后，MDP 准入还需要“触摸已停”。** 触摸 worker 因为上一条死掉后，
BUG-015 的兜底让接管继续，然后：

```
[INFO] SWEET MDSS RESOURCES: warm takeover paused; LDO -> ARC Turbo -> core-profile2 -> NoC -> DSI0 clock
[ERROR] SWEET MDSS RESOURCES: FAILED initial MDP scan resource admission rc=0xe00002eb rails=0xf token=0 NoC=1 clock=3
[ERROR] SWEET MDSS SCANOUT: FAILED initial MDP scan resource admission touched=0
```

`0xe00002eb` = `kIOReturnAborted`，来源是 `startMDPClient()` 失败 →
`cancelScanout()`。它要求 `fLifecycle.touchQuiesced`，而我的兜底故意**没有**置位
（当时的理由是“没有 token 就不能声称有栅栏”）。这个理由只对“token 收据”成立；
`touchQuiesced` 真正的含义是“触摸不会碰面板”，而一个在 live 之前就退出的 worker
恰好满足这一条——它的线程已经不在了。

- 修：兜底里置 `fLifecycle.touchQuiesced=true`，同时把
  `lifecycleParticipants()` 的栅栏复核改成**只有存在 token 时才复核**
  （没有 token 就没有可复核的对象，但仍然检查“participants 都在”）。
- 单测：`test-mh2lm-panel-lifecycle.py` 的失败 worker 用例新增断言
  `fLifecycle.touchQuiesced` 为真（这正是 MDP 准入依赖的那条）。

CI marker 151/151；tlmm-gpio / panel-touch / panel-lifecycle / display-service 全绿。

## BUG-018：B2 开关飞行模式后基带驻留 `reg=2 LIMITED`（四灰点）

**状态：未修复；`0390` `B2` 实机收官时建档，冷启动 100% 正常，不阻塞 `B3` IPA v4.1。**

**现象与证据**

- 冷启动后基带稳定自动驻留中国电信 `460-11` 4G LTE `FULL SERVICE`（`reg=1 cs=2 ps=1 rif=8 tac=0x9c72 RSRP -86~-88 dBm`，120s 6/6 稳态通过）。
- 在系统控制中心或设置手动开启飞行模式（`DMS LPM=1`）再关闭（`DMS ONLINE=0`）后，基带切回 `reg=2 LIMITED`（`tac=0`，`NAS 0x004d` 返回 `TLV 0x39 = 2` `sim_rej_info`，0 条 `NAS 0x0068` 拒绝指示、0 崩溃 SSR），状态栏图标变为四个灰点。重启设备后自动恢复 `reg=1 FULL SERVICE`。

**已确认边界（非 bug）**

- `B2` 状态下状态栏显示 **0 信号格**（四空柱）已由本机 `CommCenter` 二进制逆向确证为原版苹果策略（`SignalStrengthController`: `#I Data-only attached, reporting zero bars`），因中国电信纯 LTE 卡无 2G/3G CS 域且尚未注册 VoLTE/IMS，实测信号强度为 `-86 ~ -88 dBm`（4 格）；待 `B4`+`B6` 后自然恢复。
- `B2` 阶段无 IMEI 为 LG TrustZone `imeiprot` 屏蔽 `DMS 0x0025` TLV `0x11`（不伪造）；Pre-IPA 下偶发 `ipa_dl_opt_lte.c:550` 断言将由 `B3` 加载 `IOQcomIPA` + `ipa_fws PAS 15` 根治。

**待查方向与关闭条件**

- 核查 `DMS LPM → ONLINE` 周期内 `CommCenter` 对 `NAS 0x0033` / `UIM` / `PDC` 的重配置顺序，以及 `NAS 0x004d TLV 0x39=2`（`sim_rej_info`）与 LPM 预钳位时序的交互。
- 关闭条件：实机连续 3/3 轮开关飞行模式均自动恢复 `reg=1 FULL SERVICE` 且无 SSR、无功耗反弹。

## BUG-019：唤出系统键盘时屏幕右下角安全区偶现闪烁矩形

**状态：未修复；`2026-12-16` 实机发现，已排入后续 GPU/显示专项。**

**现象与证据**

- 在输入界面唤出 iOS 系统键盘过程中，屏幕右下角底部安全区出现短暂闪烁矩形（实机录像 `VID_20261216_205751.mp4`）。
- 不影响触控、输入流畅度与 Safari 60 Hz 帧率，与 `B2` 基带无关。

**待查方向与关闭条件**

- 结合 `HakiosMetal.bundle` GMEM / load-store 策略与 `SweetMDSS` VIG0 QSEED3 缩放窗口检查键盘动画层边界裁剪与清屏。
- 关闭条件：连续多次唤出/收起键盘右下角零闪烁且无渲染回归。


