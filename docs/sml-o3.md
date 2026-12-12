# 校准版 O3 的状态机与仿真推进

`calibration-dev` 使用 [dev 默认参数](../../../docs/simulation/gem5-calibration-options.md#访存校准参数)。
[Boost.Ext SML 1.2.0](../ext/boost/README.md) 的单头文件与许可证随 gem5 源码提供。
构建直接使用已有的 `ext/` 搜索路径。CPU 校准仓只提供构建入口、模型参数和实验。

## gem5 的 SML 扩展库

[base/sml](../src/base/sml/) 是独立的头文件库，使用已有的 `ext/` 搜索路径。
[Machine](../src/base/sml/machine.hh) 是上游 API 的唯一入口。
表是空类型。每个拥有者保存自己的状态、请求身份与时间，跨对象的同时到达在相应仲裁点处理。
使用上游默认同步分派，不启用共享队列、递归时钟或独立调度循环。
必经的 `advance` 在 fast 构建也检查转换是否成功。仅当重复通知或竞争失败有定义时使用
`tryAdvance`，调用者必须处理返回值。[基础测试](../src/base/sml/machine.test.cc)覆盖
两个所有者的独立性、重复通知、非法授予以及到期复用。

共享目录只放不依赖 ISA 和 O3 的生命周期。[O3 专用表](../src/cpu/o3/sml/)
保留流水线语义，CPU、翻译器和 Ruby 仍在各自的时钟域仲裁。
缓存权限与消息继续由 [MESIF SLICC](../src/mem/ruby/protocol/MESIF_Three_Level.slicc) 生成。
参数属于具体部件的 SimObject，事件表不读取实验名称或硬件计数。

## 一次授予的边界

[CPU::tick](../src/cpu/o3/cpu.cc) 保留活跃核的逐拍顺序、TimeBuffer 延迟和原来的停钟条件。
SML 同步处理所属组件送入的事件。时钟、动态指令身份、依赖版本、队列和端口预算仍由
gem5 持有。通知到来时先复查身份和资格。若需要重新申请端口，必须等端口实际接纳
之后才能结束等待。已经消耗的间隔不会因一次 squash 缩短。

| 生命周期 | 实现与使用者 | 关键约束 |
|---|---|---|
| 等待、续走、重新竞争 | [ServiceWait](../src/base/sml/service_wait.hh)，用于 IQ、访存、前端、Rename 与 ROB | 等待可直接续走或进入竞争，失去资格可退回等待，撤销终止任一阶段 |
| 读操作数 | [OperandProgress](../src/cpu/o3/sml/operand_progress.hh) 用于整数提前读和显式动作 | 预测授予只允许一次。读点失约后依赖就绪才能重新竞争，锁存输入与已耗服务保留 |
| 重命名结果 | [RenameValue](../src/cpu/o3/sml/rename_value.hh)，用于重命名可计算的控制常量、栈更新、零扩展 MOV、简单 LEA 和可选立即数更新 | 接纳前可重新选择。接纳后，直接计算或等真实源到齐再入队一次，撤销后停止发布 |
| 取指目标路径 | [FetchPath](../src/cpu/o3/sml/fetch_path.hh) 与 [Fetch](../src/cpu/o3/fetch.cc) | 锁定后只许处理队首，重定向后撤掉旧路径，迟到字节须核对原请求 |
| 翻译、分片、重试、接收 | [MemoryProgress](../src/base/sml/memory_progress.hh)，用于取字、LSQ 与已提交写缓冲 | 只在整笔请求达到相应边界时推进，片段计数和包的所有权留在请求中 |
| 两个先决条件 | [sml::Join](../src/base/sml/join.hh)，用于 Store 地址与数据、[MemDepUnit](../src/cpu/o3/mem_dep_unit.hh) 的寄存器与排序 | 两者可按任意顺序到达，重复通知不产生第二份候选 |
| Store 发布 | [StoreProgress](../src/cpu/o3/sml/store_progress.hh) 和 [LSQUnit](../src/cpu/o3/lsq_unit.cc) | 授权、开始发送、下游接受和结束分开，只有取得直接发送所有权的项归还对应 TSO 预留 |
| 提交重定向 | [CommitRedirect](../src/cpu/o3/sml/commit_redirect.hh) 与 [Commit](../src/cpu/o3/commit.cc) | 线程上下文写入可合并，已接纳的异常等本线程延迟事件到期，提交阶段按原因消费一次 |
| 资源预留与归还 | [StageClaim](../src/cpu/o3/sml/stage_claim.hh)，由 ROB 和 IQ 分别持有 | 在途、驻留、撤销和归还在各自的消费者上转移。一个资源完成不替另一个资源释放 |
| 服务位复用 | [ServiceSlot](../src/base/sml/service_slot.hh)，用于 [x86 Walker](../src/arch/x86/pagetable_walker.cc) 和 [连续流式写](../src/cpu/o3/non_temporal_drain.hh) | 空闲、占用、恢复三个状态。退出服务即停止积分，恢复到期时才可再授予 |
| 有序读时间戳 | [TimestampService](../src/cpu/o3/sml/timestamp_service.hh)，每个已请求服务的在途 RDTSCP 一份 | 复用 Join。时限到达和最后一次内部授予均完成，才放行读时间戳 |
| 自旋等待 | [PauseService](../src/cpu/o3/sml/pause_service.hh)，每线程一份 | 首次接纳等待退休回执，连续提示可接续服务，普通指令打断接续 |

## 前端、接收与恢复

[FrontendCoordinator::advance](../src/cpu/o3/frontend.cc) 先发送旧队首，经过
[Rename](../src/cpu/o3/rename.cc) 的组接纳检查才确认物理槽。组件前端使用零拍握手，
每次最多一个待确认的物理项。成员交付、整组收齐和实际分配各有独立的条件。
[IdqCredits::Edge](../src/cpu/o3/frontend_credit.hh) 记住开拍空位和发送宽度。
一个边沿只补入一次。开拍空位支付的前缀可使用剩余宽度直送，
本拍刚归还的槽可立即补入，最早下一拍发送。零成本成员仍带有指令和分组身份。

窗口的物理槽核算为
`Δ(queuedUnitsLive + inFlightUnitsLive) = enqueuedUnits − acceptedUnits − cancelledUnits`。
`recycledUnits` 计回收复用的槽，`fullRefillCycles` 与 `deferredBypassCycles` 按周期计。
恢复时接收方只撤销仍由自己持有的项。

[ROB](../src/cpu/o3/rob.cc) 按分配组跟踪预留及驻留成员。到达转移身份，末位所有者
退出才归还跟踪项。截断当次即标记错误路径并统计驻留成员，后续按 `squashWidth`
消化清理工作。Rename 保留尚未到释放时点的物理寄存器，重新检查下一正确组需要的
实际信用。`recoveryFirstAllocationCycles` 累积从 Rename 看见截断到首次成功分配
的周期，须与 `recoveryFirstAllocations` 一起解读。它不包含更早的预测或重定向。

[StageClaim](../src/cpu/o3/sml/stage_claim.hh) 在每条指令上分别表示 ROB 和
[IQ](../src/cpu/o3/inst_queue.cc) 的权属。两个实例共用同一张 SML 转移表。

| 当前状态 | 所有者收到的事件 | 新状态 | 名额处理 |
|---|---|---|---|
| 空闲 | 预留 | 在途 | 固定这次接纳的需求，登记在途位置 |
| 在途 | 到达 | 驻留 | 从在途表移出，只转移计费位置 |
| 在途 | 撤销 | 空闲 | 撤销成员，按组判断能否归还 |
| 驻留 | 释放 | 空闲 | ROB 退休或清理，IQ 发射或整组让位 |

例如一条 Load 可以先进入 ROB，再进入 IQ。IQ 释放后，内存重放可以重新申请它，
此时 ROB 保持驻留。零槽成员仍有独立的生命周期。预留表只保留在途成员，到达和
撤销时用末项补位，同时更新被移动成员的位置。截断在下一次接纳前完成，按线程和
序号判定所有在途成员。实际的退休和发射顺序分别由 ROB 队首与 IQ 候选队列决定。

普通成员直接持有计费量。只有多个成员共享槽时才建立按组寻址的追踪项。
第一次到达后，尚有成员在途的组即使
暂时没有驻留成员，仍持有已转入的名额。未到达就全部撤销的组从预留侧归还。
`cancelledReservations` 计成员，以下两式计物理槽，覆盖正常路径和撤销路径。

- `ΔreservedSlotsLive = slotsReserved − slotsArrived − slotsCancelled`
- `ΔresidentSlotsLive = slotsArrived − slotsReleased`

例如共享一个槽的两个成员在窗前完成预留，窗内一项到达、另一项取消，到达项仍未
退休。预留减一、驻留加一、取消一次成员，取消的物理槽为零。只有最终持有者退出才
增加 `slotsReleased`，仅看提交指令数不能推回槽的归还量。

[DynInst](../src/cpu/o3/dyn_inst.hh) 在执行确认分支或发现故障时按线程和序号归还
检查点。提前计算目标仍保留检查点，先被撤销的成员只走注销路径。
再次截断只新增未标记过的驻留成员，前一次未清完的工作继续保留。
[EdgeBudget](../src/cpu/o3/edge_timing.hh) 让同一拍的多次请求共用剩余宽度。
ROB 清理和 LSQ 端口各自持有预算，互不借用。同一窗口可核对两条等式。

- `ΔcheckpointsLive = checkpointsReserved − checkpointsResolved − checkpointsCancelled`
- `ΔcleanupLive = revokedMembers − cleanupMembers`

异常延迟事件随线程存在，清空和接管时取消。即使 ROB 已空，Commit 仍等待尚未交付的
异常。事件到期只通知核恢复推进，实际截断与其他恢复请求仍在 Commit 仲裁。

### REP 的内部进度

[RepProgress](../src/arch/x86/isa/microops/regop.isa) 在执行时选择继续、回退或结束。
[Fetch](../src/cpu/o3/frontend_fetch.cc) 对无条件内部跳转直接使用静态目标，带条件的进度更新等待控制解析。
核对进度时分别观察提交元素、实际读写字节和被取消的预留。异常与重启仍由功能微码处理。

## 重命名值的交付

在 [Rename](../src/cpu/o3/rename.cc) 试排分配组时，操作数的就绪情况和物理信用都
可能变化。上次判为直接计算或延迟计算的成员可以回到普通路径。全组接纳之后，
直接计算者沿用 x86 的功能语义，写入自己的新物理版本。延迟计算者由
[IQ](../src/cpu/o3/inst_queue.cc) 挂到真实生产者的依赖边上，就绪后从队首逐笔处理。
后继即使在一次通知中连续就绪也不会递归执行。已发布的值按原有 RAT 历史回收。

[RenameValue](../src/cpu/o3/sml/rename_value.hh) 只决定由谁发布真实的物理值。
偏移决定能否省去一次端口服务。普通 ADD/SUB、INC/DEC 和单基址 LEA 仍按
x86 语义计算，包括所需的标志片段。内存操作、分组成员、部分寄存器、RSP
和分段来源均不参与这条路径。

* `renameImmediateLimit=N` 的有符号范围是 [−N,N)。SUB 先检查编码再取反。
  当前取 N=1024。
* `renameOffsetMergeLimit=M` 为非零时，已有非零偏移的源与本次位移相加后
  还须在 [−M,M) 内。第一条可使用完整编码。取 N=1024、M=256，连续
  三条加 127 的累计值为 127、254、381。第三条申请普通执行，在新版本上
  结束累计。正 1024 则在第一步就不符合编码范围。
* `materializeImmediateFlags` 只检查已经进入 Rename 的同线程成员。跳过 NOP 后，
  若遇到的第一条操作读取本次更新实际定义的 CC 片段，本次更新也走普通执行。
  单字节形式看微操作标志，多字节形式核对 XED NOP 及单成员条件。
  不额外等待下一包，未到达的消费者可以观察到不同的时序。
* `renameDirectJumps` 仅处理组件前端单成员、64 位操作数的直接无条件 JMP。
  Fetch 仍校验预测目标。在 Rename 已有全部真实源时，由原来的
  [jmprel](../src/arch/x86/isa/microops/regop.isa) 计算体系结构 PC。
  仍保留分配、ROB、检查点和退休。到 IEW 实际接收才发分支解析通知，检查
  是否恢复并归还检查点。条件跳转、间接跳转、CALL 和 RET 不通过此项。
  同线程的在途前驱须为已解析且预测正确的直接无条件非调用转移，
  当前跳转须预测为取。`rename.directJumps` 记录满足这些条件并实际接纳的次数。
* `pauseServiceCycles=0` 关闭额外时序。正值 N 表示每条 PAUSE 的活动拍数。
  第一次接纳末成员后等待同序号的退休回执，再服务 N 个边沿。连续 PAUSE 可复用启动，
  中间插入其他指令即断开。错误路径只撤销受截断的服务。
  `rename.pauseWaitCycles` 含启动等待，`CPU_CLK_UNHALTED.PAUSE` 只计活动，
  `PAUSE_INST` 按退休指令计。两个功能成员按来源分别承担 DSB 4 个交付单位、11 个退休槽，
  或微码 7 个交付单位、7 个退休槽。两条路径都不排空存储。
* RDTSCP 在 ROB 头等待较老执行和加载完成，按 `orderedTimestampServiceCycles` 服务。
  已退休存储可以继续写出。显式前置 MFENCE 仍会等待存储完成，后置 LFENCE 独立计时。

### 有序指令的来源和执行

[ordering.hh](../src/cpu/o3/ordering.hh) 统一给出每个功能成员的交付、分配和退休需求。
`expandOrderingInstructions` 打开栅栏和 RDTSCP 的来源差异及时间戳内部工作。
成员由 ISA 定义，即使关掉额外时序也保留。当前两成员的栅栏只有末成员执行屏障。
Marker 识别末成员。内部微码使用的屏障不匹配架构指令分类。

| 指令 | DSB 交付 / 槽 | MS 交付 / 槽 | 执行与释放 |
|---|---|---|---|
| LFENCE | 4 / 9 | 5 / 5 | 两次整数动作。Rename 等待末成员退休才放行年轻指令 |
| MFENCE | 4 / 7 | 3 / 3 | 存储地址口、数据口各一次，末成员等旧写完成后开始服务 |
| SFENCE | 2 / 2 | 无专用 MS 展开 | 与 MFENCE 共用写端口，保留写屏障语义 |
| RDTSCP | 4 / 27 | 23 / 25 | 6 个功能成员加 15 次内部整数授予。每拍至多争取一次，真实占用发射宽度和配置的整数端口 |

无目的寄存器的执行动作也可以先结束值发布。IQ 用 `memOpDone` 记录内存依赖释放，
允许写回在寄存器发布之后独立清除读写屏障。否则 Marker 后 RET 的栈读取会一直等待。
时间戳内部动作无独立寄存器和退休项，端口构成仍是近似，不能由总动作数恢复微码顺序。
依据见[顺序指令控制](../../../docs/calibration/measurement/runtime-boundaries/analysis.md#sml-ordering)。

### 已提交的非临时写

在 [LSQ](../src/cpu/o3/lsq_unit.cc) 的普通、单行、可合并写路径，
MOVNTI 获得写出资格且有行信用时才尝试接纳。打开新组需获得服务位，重试不改写字节掩码。
同一行的紧邻写合并实际物理字节，覆盖全部 64 B 时以整行完成时间取代本组暂定的部分行时间。
切换行或普通写到达时封闭当前组。不同组可重叠，只保留最晚的完成时间。
SFENCE、MFENCE 在普通写响应之后等这个时间到达。读写数据、故障、全局写序仍经原有
TSO 和 Ruby 控制器。这里只模拟连续标量流的接纳和等待，不生成 WCIL 消息。
交错回访多行、跨行、向量 NT、未经过写缓冲的特殊访问与真实 cache bypass 不在这项近似内。

[IEW](../src/cpu/o3/iew.cc) 在真实交付时为独立的单成员直接结果和 NOP
计入 `UOPS_ISSUED.ANY`，另以 `directUnits` 列出该部分。这样可以用同窗差分
恢复仅进入调度器的统计。临时执行成员、栈吸收、控制常量以及共享组的旁路
不增加此项。IQ 名额和端口授予仍按实际需求处理。

dev 用 `targetRevisitBytes=64` 和 `targetRevisitCycles=2` 限制
[BAC](../src/cpu/o3/bac.cc) 对同一对齐区内的已取分支目标再次查询的最早时刻。
它保留当前预测的交付时点、FTQ 所有权与 DSB 吞吐限制。同一 64 B 对齐区内两次查询至少相隔 2 拍。

## 执行时点和唤醒

一条依赖 Load 的加法可以在预测结果到达前先占用整数执行口。某一边沿上若有多个
源同时提示同一消费者，[IQ](../src/cpu/o3/inst_queue.cc) 按动态序号去重，再与
普通候选统一按年龄仲裁。真正拿到端口才从 Fresh 进入 Reading。到读点复查依赖与
该端口的转发时间。若值未到，释放本次写回责任，保留调度器项和早读记录，进入
Waiting。实际源到齐后进入 Candidate，失去资格可退回 Waiting。得到新服务才锁存。
一旦已锁存或撤销，迟到的提示不能触发下一次预测。

按 START/END 的差量核对
`ΔearlyReadsLive = earlyReadGrants − earlyReadSatisfied − earlyReadRegrants − earlyReadCancelled`。
其中失约到重新授予之间仍算在途。显式动作和提前读共用上表，显式动作仍自行持有
已锁存的输入、预定读点和未发布的效果。`actionReadMisses`、`actionRegrants`
包括这两种动作，不能用它们替代早读子集的守恒式。

[绑定](../src/cpu/instruction_action.cc) 对带有语义要求的每一个输出逐一核实输入，
检查重叠边和遗漏。实际读点复核未锁存输入。对于从授予起的最短执行拍数 D、授予拍 g、
端口 p 上输入可用时点 A 和输入到输出约束 L，
[TimedAction](../src/cpu/o3/inst_queue.cc) 用
`max(g + D, max_i(A(i,p) + L(i,o)))` 求边约束输出 o 的下界。
独立计算可分别锁存，失约只重试缺少的部分。具名计算与统一发布点沿用自己的定义。
有故障风险的效果仍须完成检查，异常由 Commit 按程序序交付。

[operandDeadlines](../src/cpu/o3/edge_timing.hh) 在授予成功后对每个被引用的输入
只取一次可用时点。32 位 MULX 的乘积占 p1，低、高结果各自请求一次服务。
同一目的的架构读者只可见最后写入的高半。64 位低半由乘积直接给出，高半再竞争 p5。
两种位宽都保留旧 RDX 和显式源依赖。端口选择依据和辨识局限见
[MULX](../../../docs/simulation/gem5-x86-semantics.md#mulx-的两个结果)。

[执行端口](../src/cpu/o3/fu_pool.cc) 分开处理候选掩码、服务间隔、转发路径和真实授予。
同一就绪堆中，所有成员都持有同一个 IQ 的信用且共享一项已用尽的资源时，选择器可以
停止本轮对该堆的访问。普通整数动作要求服务和家族相同。独立配置的时序动作即使
端口掩码相同，也只能在全部物理端口都已占用时一起停止。单个源未到、Store 缺少
第二项联合服务、融合、隐式执行、整数除法和让出调度器信用的情况仍逐项检查。

[ReadyOrder](../src/cpu/o3/ready_order.hh) 为每个就绪堆固定一个链表结点，按最老候选的
序号移动结点。整数 ALU 类包括条件置位、普通算术、计数器读取等多种工作。对其中
独立分配且占发射槽的动作，原生服务按服务名分堆，显式时序动作按实际端口掩码分堆。
例如 p0/p6 用完后，同样要这两个端口的 RORX 不能再发射，能用 p1 的加法仍可竞争。
每种实际出现的掩码只增加一个就绪堆。分配组内的成员保留原类。其他操作
保持原分类，统计仍用指令的 OpClass。弹出、撤销或推迟一个候选后从当前位置的后缀
继续选择。因资源不足停止的堆在本轮不会重新访问，下一轮按更新后的年龄排序。

对使用同一具名服务和覆盖规则的成员，`serviceReady` 记录最早可再次尝试的绝对拍。
例如两个候选端口的已耗间隔分别到第 20、24 拍，第 17 拍证实都忙，则跳过该类在
18、19 的探测。到 20 时再次检查，不预占端口。浮点除法先逐口合并服务间隔与
跨类别切换时点，再取所有口的最小值。计数器读取共用上次授予留下的间隔。只有本拍
端口忙时，下一拍就会重查。
更年轻的不同需求加入或调度器收回信用时立即丢弃整堆结论。被撤销的队首仍可弹出。
直至堆清空后才会重新建立共同条件。

`executionChecks` 记录进入候选检查的次数，`executionClassStops` 记录检查后本轮
停止访问整堆的次数，`executionHeldClasses` 记录因服务间隔未到直接略过该类的次数。
每拍可涉及多类，三者都不能直接换算成硬件停顿拍数。该优化也会改变逐次尝试累加的
端口忙计数。验证顺序应先对齐退休、发射、真实授予和模拟周期，再比较检查量及宿主时间。

[ExecutionBatch](../src/cpu/o3/execution_batch.hh) 仅合并同一同步
[EventQueue](../src/sim/eventq.hh) 内连续、同 Tick、同优先级的同类到期记录。
首项随事件保存。相同排序键仍遵循后入先出。处理多个记录时，余下部分在原队列
位置保留续行事件。若某条记录引入更早执行的事件，立即交回队列。
`executionEndpoints` 计实际处理的记录，`executionCallbacks` 计进入批处理的回调，
`executionPreemptions` 计中途让出。三者均不含其他 gem5 回调。

整数执行的三个时点、提前读、显式动作步骤、普通 FU 完成、LSQ 本地与转发写回
分别持有同一个 `EndpointQueue` 模板。每类只保留八个最近的批指针，按到期拍取模
定位，再比较完整 Tick、优先级和 gem5 队列内的实际队首。碰撞时创建独立事件，
不会挪动旧事件或合并被其他来源隔开的两段。早读仍按原来的 Tick 偏移执行。
撤掉最后一条记录时取消空事件。IQ 和 `lsq0` 各自记录上述三项统计。每次回调处理的记录数按各自端点数除以回调数计算。

有正常下一拍时由核内各阶段消费到期项。CPU 将停钟时才合并前端到达、IQ 选择和
LSQ 完成三个期限，预约最早合法边沿。选择阶段已结束时最早是下一拍。
除法器保留已耗服务间隔，结果转发跟踪实际到期的消费者。
翻译和下游阻塞通过完成与 retry 继续；本地口宽用尽仍有下一边沿的通知。
不跨过活跃线程的中断检查、TMA 观测、恢复或 Store 排空。

## Store 的字节核对与数据交付

[LSQ](../src/cpu/o3/lsq_unit.cc) 先选择合格的生产者，验证物理字节覆盖和地址、数据就绪条件。
完整前递使用普通服务延迟和地址时序限制，结果交付受 Load 完成端口预算约束。
跨行、部分覆盖和已提交写缓冲分别核对覆盖与重放资格。

## 核外与测量

指令翻译成功时，[前端](../src/cpu/o3/frontend.cc)记下物理地址中 4 KiB
页号的低 16 位。Store 命中这个集合时，仍逐行核对在途取指、待填充项和年轻指令。
未命中时可跳过这次查找。集合只增不减，地址混叠只增加查找，不会撤掉有效记录。
未来的取指仍查询较老的未完成 Store。

[LSQUnit](../src/cpu/o3/lsq_unit.cc) 只将已安装的需求 Load 请求加入阶段观察集合。
执行完成、撤销或解绑后移除。每次观察核对当前请求身份和故障，再区分翻译、接纳、
响应及完成。等待退休的 LQ 项仍占实际容量。窗口内的分配按程序序进入
[TMA](../src/cpu/o3/tma_stats.cc) 队列，退休消耗队首，截断按实时组尾回收后缀。
单独注销仍按分配组查找，不会把窗口外分配计成窗口内退休。

[LSQ](../src/cpu/o3/lsq.cc) 保留原请求和已接纳的片段。原地址服务可续走时不重复
申请 AGU。需要重新做地址工作时进入真实竞争。依赖检查按物理片段、字节覆盖和
程序序查找已有写入，撤销后只允许旧回包结清所属请求。协议许可、确认与事务仍由
Ruby/SLICC 负责，网络沿用 Garnet，DRAM 沿用 gem5 的 MemCtrl 和 DRAMInterface。

单包和分片共用 [PacketProgress](../src/base/sml/memory_progress.hh)。
按地址顺序记录被下游接纳的前缀，拒绝时停在第一个未接纳片段，重试从该处继续。
响应可乱序，数据与 snoop 处理结束后才扣减在途数。本地访问按原虚拟地址的偏移量
写回，跨页的物理地址无需连续。翻译在中途失败时只允许已经验证过的合法前缀。

权限预取 `StoreOwnershipReq` 本身没有 CPU 响应。[LSQUnit](../src/cpu/o3/lsq_unit.cc)
遇到拒绝时保留原 Store 的重试责任。下游一旦接纳，[RubyPort](../src/mem/ruby/system/RubyPort.cc)
释放请求包，[Sequencer](../src/mem/ruby/system/Sequencer.cc) 的
`m_store_prepare_outstanding` 持有排空责任，到 `storePrepareComplete()` 才扣回。
普通 Load、
已提交的 Store 数据及原子请求仍由各自的响应路径结清。

在每个核的同一对端点上分别验证以下三条等式。前两条的统计属于 LSQ，第三条属于
该核私有缓存的 Sequencer。协议完成可能落到下一窗口，须保留在途数的变化。

- `ΔstoreBufferLogicalLive = storeBufferOffloaded − storeBufferLogicalCompleted`
- `ΔstoreBufferLineLive = storeBufferOffloaded − storeBufferMerged − storeBufferCompleted`
- `ΔstorePrepare.outstanding = storePrepare.accepted − storePrepare.completed`

手动多核实验的每核退休窗口要求各自有 START/END。只由协调核打点的跨窗口实验
须显式选择 `window_scope: coordinator`。此时任务窗口内包含在协调核边界读取的
其他核统计，`sampled_cpus` 标明这些核，不为它们构造本地退休窗口。
[Marker 约束](../src/cpu/o3/probe/calibration_marker.cc) ·
[窗口结算](../src/sim/calibration_stats.cc)

## 到期通知与流水线槽位

就绪队列只跳过已证明受共同条件限制的候选。同一时刻、优先级的连续回调可合并，插入新事件时按 EventQueue 顺序让位。
IQ 的延迟完成通知也经过到期队列，优先级仍为 `Default_Pri`。从安排到通知结清期间，
`wbOutstanding` 阻止提前排空。旁路可见和提交可见的时点独立。
[TimeBuffer](../src/cpu/timebuf.hh) 每拍仅释放越过历史边界的那个槽，
清掉有效指令、完成列表、分支决议和所有已配置线程的信号，保留容器容量。
各连线的读写相对距离由流水线延迟决定。

## 批量启动与上游边界

按 [O3](https://www.gem5.org/documentation/general_docs/cpu_models/O3CPU)
保留指令执行、内存响应和提交的职责。SML 用
[同步事件](https://boost-ext.github.io/sml/overview.html) 表示这些操作的合法顺序。
协议转换与消息调度保留在 [SLICC](https://www.gem5.org/documentation/general_docs/ruby/slicc/)。
本分支没有替换网络或 DRAM 时序模型。

[检查点](https://www.gem5.org/documentation/general_docs/checkpoints/) 仍由 gem5
序列化和恢复。v26 的 [m5.fork](../src/python/m5/simulate.py) 需要 drain；
[KVM](../src/cpu/kvm/base.cc) 限制 fork 后的恢复。短窗口批次只共享只读的
启动内存文件。[PhysicalMemory](../src/mem/physical.cc) 校验存储号、地址段长度、
常规文件和匿名后备条件，在原有主机地址建立私有映射。每个进程独立写入客体内存，
检查点原件和其他进程不可见。原 gzip 恢复仍可用，提前到达文件末尾会报错。

dev 的 RuntimeReady 启动检查点通过 [System](../src/sim/System.py) 的
`sparse_checkpoint` 保存只读 `.pmem.raw`。对象 HANDOFF 用 `checkpoint_base`
指定同一代次，并保存相对基底的位图和 `.pmem.delta`。恢复时按
`m5.cpt` 的 `delta_base` 映射原始基底，再按位图覆盖变化的页，包括变为全零的页。
关闭临时映射后仍需保留原始文件。内核、initrd、根盘和对象输入的依赖见
[共享启动](../../../docs/simulation/gem5-runtime.md#共享启动)。
deploy 沿用自己的压缩初态。

[Garnet](../src/mem/ruby/network/garnet/InputUnit.hh) 在插入和取出 flit 时维护输入端
的实际缓存数。空端口跳过 VC 候选扫描，已分配但暂时空的 VC 仍保持原归属。
路由、信用、仲裁指针、链路时点和 DRAM 服务规则不变。

[统计层级](../src/python/m5/stats/__init__.py) 沿用原有父子遍历与向量命名，
复用 gem5 初始化时建立的 SimObject capsule 绑定普通对象。无 capsule 的对象
仍按原规则寻找父统计组。[统计初始化](../src/python/pybind11/stats.cc) 在 C++ 按原组序遍历两次，先逐项
检查并处理隐藏名，再启用。遗留线性统计的顺序和导出、窗口内计数位置均保持独立。

## 验证入口

构建、定向单测、资源守恒诊断与离线比较见 [CPU 操作手册](../../../docs/workflows.md#gem5-目标与初态)。
[访存校准结果（仅本地）](../../../docs/calibration/coherence/data-sources/analysis.md#sml-memory)按参与核数汇总。
模型边界与分工见[整机设计](../../../docs/simulation/gem5-simulation-framework.md)。
