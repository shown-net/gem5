# 模型观测与统计口径

[配置入口](README.md) · [事件表](../../../configs/spr/events.yaml) · [选择器与读数](events.md) · [ROI 与观测边界](../doc/roi.md) · [整机总览](../doc/README.md)

先确定计数的对象，再看动作发生在哪一拍。投机动作按发生时刻归窗，后续撤销不回扣。退休类只计成功退休的对象。一条跨窗指令可以在窗前取得端口、在窗内启动、在窗后退休。私有项与共享项各用哪个窗口，见[多核窗口怎样组合](../doc/roi.md#多核窗口怎样组合)。

## 统计总项与明细

| 观察对象 | 计数关系 |
|---|---|
| IQ 拒绝 | `iqMathOnlyRejects`、`iqStoreAddressOnlyRejects` 和其他单一原因各自独立。多因或无法唯一归类的拒绝记入 `iqUnclassifiedRejects` |
| 锁后普通读 | 只取行、监听登记、地址订阅、同址推迟、首次失效和提交重试处于不同阶段。一个登记可多次等待或被其他恢复撤销 |
| 普通写 | `storeBufferOffloaded` 按逻辑写，`storeBufferSplitStores` 是其中同页跨行的部分。发送按逻辑写与行包分列，合并次数单列。跨页直接写另计 `splitPageStoreServices` |
| MXCSR | `mxcsrReplays` 属于 `mxcsrChecks`，一次核验可能导致重试。`modelMxcsrStores` 按退休状态写计 |
| REP | `repOrdinaryElements` 和 `repProgressElements` 分别记录普通路径与显式进度路径的元素，互斥。`repProgressUpdates` 按更新次数 |
| 页表服务 | 请求、查找授权、端口拒绝、累计等待周期和完成遍历分列。一笔请求可以重查，一次遍历可以发出多笔请求 |
| L1 填充 | 非空深度按 1 至 16 项及至少 17 项分档，非空周期只计一次，项周期按占用积分。PENDING、PENDING_CYCLES 和需求读活动信号从首次消费者登记开始，提前取行独占时只保留资源占用。`detachedOnlyPending` 只计首次普通消费者登记前的部分，不能再加到 `detachedReadPending` |

### 窗口两端的核外在途数

`currentDemandDataReads`、`currentDemandCodeReads` 与 `currentDataAndWalk` 都是边界存量，展示值取终点。核对守恒需要取原始结束值减开始值。只看终点会漏掉在 START 之前已发出的请求。

- `OFFCORE_REQUESTS.DEMAND_DATA_RD` 包含第一次接管二级硬件预测的需求。每笔带需求的事务结束时计入 `modelDemandReadLatency` 的一个桶。请求数减直方图的总增量应等于 `currentDemandDataReads` 的变化。
- `OCR.DEMAND_DATA_RD.ANY_RESPONSE` 的分类在返回途中已经固定。`modelPromotedReads` 和 `modelPromotedResponses` 分别是需求加入和应答归类的子项。两端各减掉对应子项，可以比较原本就是需求读的事务。若窗口边界有仍在途的已接管请求，不能直接把全部在途变化都归给普通读。
- 需求取指用 `OFFCORE_REQUESTS.DEMAND_CODE_RD`、`OCR.DEMAND_CODE_RD.ANY_RESPONSE` 和 `currentDemandCodeReads` 核对。私有侧原发数据读与页表遍历合用 `trackedDataAndWalk`、`trackedDataAndWalkResponses` 和 `currentDataAndWalk`。这组三项排除预取。
- 对消息队列，`XQ.modelEnqueues` 减 `XQ.modelDequeues` 等于 `XQ.modelCurrent` 的变化。`XQ.modelPeak` 从上次复位起算，不表示窗口独有的峰值。

## 计数边界

| 项目 | 当前计数条件 |
|---|---|
| `stackEngine.branchCheckpoints`、`stackEngine.branchRestores` | [栈引擎](../doc/rename.md#栈地址怎样跨过一次分支)按接纳的控制指令记恢复边界。恢复时，保留边界仍为持有 ROB 名额的控制指令才计入后者。两项都不能推算实际复制的 RSP 快照数 |
| `resultForwarding.lateSources` | 写回后绑定的标量物理来源按实际片段计数。只有一个片段时，预测和实际读取共用一次绑定 |
| `sharedIQ.executionFenceBlocked` | 选择时实际遇到较老栅栏才计。单线程扫描可以在首个受阻者处停止，整轮已知受阻时可以免查。由此无法反推所有受阻动作数或受阻拍数 |
| `Dcache.dataFillInstallServiceCycles` | 按窗口内实际传输时间积分，撤销时停止。控制器的检查次数与传输时长分开 |

`rename.immediateFlagActions` 计 Rename 接纳的整数先发、标志仍需调度的更新，包括随后被撤销的工作。未采集的诊断项保留为缺失。

## 分配与等待

`RS.EMPTY` 观察还要发射的调度项。已发射的读即使仍占重放位置也不再算等待。显式 LFENCE 和 MFENCE 的末微操作等待队首服务期间保留 IQ 位置，统计 RS 时排除。SFENCE 和锁指令的内部屏障仍按实际发射状态计量。由空到非空形成一次 `RS.EMPTY_COUNT`。完整队首组遇到写队列不足和分配宽度要求的余量不足都能形成 `RESOURCE_STALLS.SB`。串行交接由 `RESOURCE_STALLS.SCOREBOARD` 记录。

`EXE_ACTIVITY.BOUND_ON_LOADS` 要求有待发射项、在途需求读且没有执行端口动作。`BOUND_ON_STORES` 从写资源压力中扣除有在途需求读且没有端口动作的周期。独立读写都已发射、RS 为空时，仍在等待的读会抑制写停顿计数，此时两项都可能为零。`RESOURCE_STALLS.SB` 单独记录分配阻塞。

[写队列](../../../src/cpu/o3/lsq_unit.cc)按实际经过的核心周期积分。判断分配容量用 SQ 内的项数与仍持有名额的已提交逻辑写数之和，等于上限的周期记入 `sharedStoreFullCycles`。最早的组为普通写且行缓冲占满的周期记入 `committedStoreLineFullCycles`。两者都可能没有新写正在分配。队首组缺少 SQ 名额时另记 `sbUnavailable`，同时缺少其他资源或受屏障阻挡的周期可重叠。

`sharedStoreEntryCycles` 累计 SQ 项与尚未收到确认的行组之和，`storeAdmissionLogicalEntryCycles` 累计 SQ 项与尚未完成的逻辑写之和。减去对应的 `storeBufferLineEntryCycles` 或 `storeBufferEntryCycles`，均得到 SQ 项的累计占用。默认在 L1 接纳普通写时归还名额，等待回复的行组仍计入占用。直接将上述两项总数除以窗口周期，结果都可能超过 112。

## Top-down 槽位与比例

`TOPDOWN.SLOTS` 等于至少有一个活动线程的核心拍数乘分配宽度，默认每拍 6 槽。四个一级信号由各自事件产生。

| 一级信号 | 计量边界 |
|---|---|
| `UOPS_RETIRED.SLOTS` | 普通退休槽及内部序列实际退休的槽 |
| `TOPDOWN.BAD_SPEC_SLOTS` | 实际分配后撤销的普通槽和内部取消槽，加上各线程恢复停顿周期之和乘宽度。`revokedSlots` 与 `recoverySlots` 分开保留 |
| `IDQ_BUBBLES.CORE` | 普通 IDQ 在延迟接收容量内的缺口，微码占用时改取[序列接收状态](#有序指令与微码计数) |
| `TOPDOWN.BACKEND_BOUND_SLOTS` | 后端有明确阻塞且普通、内部接纳均为零的拍数乘宽度。包括前包尚欠端口导致下一包无法分配，排除恢复、单纯缺供和部分接纳 |

`TOPDOWN.BR_MISPREDICT_SLOTS` 是错误推测的子集。分支错判和方向改变的撤销与恢复归入分支代理，系统调用、异常和浮点辅助的取消留在非分支部分。`TOPDOWN.MEMORY_BOUND_SLOTS` 限于后端全阻塞槽，按写余量不足、串行排写、有需求读等待且无端口动作的并集计。例如 LFENCE 等待冷读时，调度队列即使为空，也可能满足最后一项。

跨端比较按 SPR 公式用四个一级原始槽之和归一化，另列 `一级槽位和 / SLOTS` 检查覆盖。边界丢弃用固定 `SLOTS` 作分母，修正前端比例和取指延迟。公式由修正后的前端、后端与退休比例求错误推测比例。模型保留各项原始观测，不用余差填槽，比例标为 `tma_diagnostic` 代理。

## 从端口授予到执行启动

以[提前唤醒的 IMUL](../doc/scheduler.md#为什么允许提前唤醒)为例。下表用假设的核心拍说明同一条乘法各项计数何时增加。

| 拍 | 实际动作 | 模型记账 |
|---|---|---|
| 104 | 预测读可用，乘法取得一个端口 | 对应端口加 1，尚未启动 |
| 105 | 读点缺少真实值，保留 IQ 和已耗服务 | `sharedIQ.loadHintMisses` 加 1，执行启动加 0 |
| 112 | 读写回，乘法重新获准并启动 | 端口和 `sharedIQ.actionRegrants` 各加 1，执行启动加 1，IEW 不重复交付 |
| 以后 | 若乘法被撤销 | 保留两次授予和一次启动，乘法没有退休槽和退休指令 |

`sharedIQ.instsIssued` 记录实际消耗的发射槽，包含重试、除法追加动作和时间戳内部动作。`sharedIQ.iqIssuedOps` 不含独立调度的时间戳内部动作。`iqIssuedOps`、`iqAdmissionBlocked`、`iqObservedCycles` 和 `iqOccupancyEntryCycles` 直接按共享 IQ 记录标量。`issuedInstType` 按动作次数分组，零槽动作也会计入。`iew.numSquashedInsts` 记录执行时跳过的撤销成员。这些读数均与 IEW 实收单位分开。

`sharedIQ.loadHintGrants` 只统计凭需求读提示取得的整数端口，`secondLoadHintGrants` 是其中落在第二个提示边沿的子集。读点分别计 `loadHintStarts`、`loadHintMisses`、`loadHintCancels`。显式动作的失约独立计入 `explicitReadMisses`。`actionRegrants` 汇总实际再次获授，跨窗时无法逐笔配对。`executionPorts.acceptedByFamily` 按 7 个类别和 12 个端口统计实际授予，`none` 包含未归入整数族的显式动作。

若第 105 拍就能取得真实值，启动归第 105 拍，端口仍归第 104 拍。若 START 落在两者之间，窗内可以只有启动。单条动作未启动也不能证明线程当拍停顿，还要检查该线程其他动作。

## 前端、分配、执行和退休

| 模型事件或诊断 | 产生者与单位 | 触发及重复条件 |
|---|---|---|
| `IDQ.MITE_UOPS`、`IDQ.DSB_UOPS`、`IDQ.MS_UOPS` | 前端来源交付单位 | MS 包含[内部控制](../doc/frontend.md#内部控制与可分配工作)。跨拍只计本拍新增量，等待、拒收和 Rename 确认不再加数 |
| `IDQ.msDeliveryCyclesGE` | MS 单拍交付至少 2 至 7 个单位的周期 | 与 MS 总量及活动周期同源，各阈值互相包含。重放不可当成同一次硬件采样 |
| `ICACHE_TAG.STALLS` | [Fetch](../../../src/cpu/o3/frontend_fetch.cc) 的标签等待代理 | `ICACHE_TAG.translation` 与 `STALLS_ISB` 的周期并集。前者要求活跃翻译仍需字节、无译码背压且超过默认 6 拍重叠，后者要求合格的预测请求被满窗口挡住且存在已确认 L1I 缺失。`fullRefills` 还包括没有下一请求的满窗拍 |
| `ICACHE_DATA.STALLS` | 需求侧已知缺失且译码未背压的周期 | 首次确认缺失到回包期间有当前字节需求才计。多个请求同拍只计一次。与标签等待可以重叠 |
| `L2_RQSTS.ALL_CODE_RD` | 指令字节请求到达私有 L2 时按请求携带的特权级区分 `_USER`、`_NONUSER` 和 `_UNKNOWN` | 三项相加等于总请求数。来源不明时不能把剩余量归给内核。退休指令数和代码行数都不能代替请求数 |
| `L2_RQSTS.CODE_RD_HIT` | MESIF 私有控制器发起取指的 L2 命中服务 | 以 L2 实际驻留为准。L1D 提供更新的字节时，同一请求仍可在 L2 查到标签。L1I 直接命中、只在 L1D 保留或仅等待已有服务时无新命中 |
| `frontend.allocationWidths`、`allocationSlots` | 普通分配成员分布与槽数 | 分布含跳过的零成员拍，频数和还原观测拍，加权和还原成员数。融合等情况下成员数与槽数不同 |
| `UOPS_ISSUED.ratGroups`、`ratBypassSlots` | 普通正成本接纳次数及旁路槽 | 分配成立时记录。旁路已包含在总槽中 |
| `UOPS_ISSUED.ANY`、`CYCLES`、`deliveryCyclesGE` | 分配单位、有分配的线程拍、每拍至少 2 至 7 个单位的线程拍 | 合并 RAT 成功分配和微码内部接纳，含旁路与事后撤销。每拍每条阈值最多计一次。预留、IEW 实收、IQ 重发均不重复计。重发另查 `iqReissues` |
| `UOPS_DISPATCHED.PORT_*` | 物理端口实际授予 | 每次授予都计，含失败试读、重新授予和联合取得的额外目标通道。未获准时计 0，未知端口不分摊 |
| `UOPS_DISPATCHED.modelForwardStore`、`modelForwardInteger` | 前递等待时失败试读的端口子集 | 按写数据与整数消费者分列。实际获授已进入对应 PORT，无执行启动 |
| `UOPS_EXECUTED.THREAD` | 执行动作启动次数 | 满足该动作的实际启动条件才计。提前授予、独立结果到期与最终写回都不额外增加启动数 |
| `UOPS_EXECUTED.CORE`、`CORE_CYCLES_GE_*` | 整核执行启动及阈值周期 | 先按核心拍累计实际启动的动作，再判断整核阈值。当前 SPR 每核一个线程，保留整核与线程各自的事件名 |
| `UOPS_EXECUTED.CYCLES_GE_*`、`UOPS_EXECUTED.STALLS` | 执行启动对应的线程周期 | 同一线程当拍启动数达到阈值就给该阈值加 1。活动线程启动数为 0 记一次 STALLS。阈值彼此包含 |
| `UOPS_RETIRED.SLOTS` | 退休槽 | 普通退休组在末成员提交时结算。内部序列按退休进度和入口记账。不能由分配槽或端口数换算 |
| `INST_RETIRED.ANY` | Commit 架构指令 | 一条指令完成退休计一次。功能成员、物理分片、重试和中间进度不增发退休指令 |
| `commitStats0.numUserInsts` | [Commit](../../../src/cpu/o3/commit.cc) 在计架构指令时检查用户态 | 同核同窗用 `INST_RETIRED.ANY` 减去此项得到非用户态指令数。跨特权级指令按退休计数时的模式归类 |
| `BR_INST_RETIRED.ALL_BRANCHES_USER` | [分支退休](../../../src/cpu/o3/core_stats.cc) 按架构分支最后一个成员的退休模式分类 | 和用户态指令使用同一提交边界。系统转移内部可能改变 CPL |
| `BR_INST_RETIRED.FAR_BRANCH`、`BR_MISP_RETIRED.ALL_BRANCHES` | [页故障及中断入口和返回](../doc/branch.md#从内核返回时如何计数) | 页故障和外部中断的实际入口计内核远分支。内核 IRET 的恢复目标变化不计误预测 |
| `MEM_INST_RETIRED.ALL_LOADS_USER` | 在读指令最后一个成员退休时检查 CPL 3 | IRET 在内核读栈，返回用户态时计入用户 load。特权归属不改变总量 |
| `MEM_INST_RETIRED.ALL_STORES_USER` | 检查所有写成员是否都在 CPL 3 退休 | 混合特权的写另计 `ALL_STORES_MIXED`。一条读改写可分别计入读和写 |

[IEW](../../../src/cpu/o3/iew.cc) 的 `iew.dispatchedInsts` 按实收动态成员计，含旁路和零成本成员。RAT 接纳后若在抵达前撤销，已发生的分配仍保留。恢复终点还要求成员有正成本的分配记录。NOP、消除移动、清零和符合条件的直接跳转即使绕过 IQ 也可满足这一条件。吸收的栈调整与辅助成员不能单独结束恢复。

[FUPool](../../../src/cpu/o3/fu_pool.cc) 获得实际端口时调用 `recordPortGrant`。[执行资源](../../../src/cpu/o3/int_execution.cc)或 [IQ](../../../src/cpu/o3/inst_queue.cc) 在启动时调用 [recordExecutionStart](../../../src/cpu/o3/core_stats.cc)。一个动作含多项独立计算时，第一次实际锁存才启动，补读其余输入不重复计。

## Linux 系统服务

选择 `{core}linuxService.` 下的[模型统计](../../../configs/spr/events.yaml)后，[观察器](../../../src/cpu/o3/probe/linux_service.cc)监听成功提交和内核入口。`kernelRetirement` 按系统调用、中断和异常返回等边界分类，记录提交次数与距前一条宏提交的周期。`numUserInsts` 按退休时特权级归类。协调窗口内没有本地 START 和 END 的被采样核心，其服务统计标为 `not_applicable`。

### 系统调用与故障

`calls` 记录本核 START 到 END 的系统调用和异常。先检查 `entered = matched + incomplete` 和 `sysret = matched + unpairedSysret`。两边均完整时才对完整调用数求平均。IRET 另记。用户页故障是用户故障的子集，内部 ReExec 重试不算故障。短循环用无调用对照核对业务指令和调用总增量，预热不进入正式计数。

提供调度符号时，`calls` 还按下表 11 至 16 的顺序给出 `newTask`、`switch`、`tryWake`、`futexWait`、`futexWake` 和 `wake`。它们只统计本核窗口内的函数入口，独立于时间线容量。未提供符号时省略这六列。核对顺序、等待区间和唤醒对象仍需完整的时间线。

`interruptVectors` 在实际接收外部中断时按向量号计数，`vector0` 至 `vector255` 与 `nonX86` 之和等于 `calls` 的 `interrupt`。按该 guest 内核的 `arch/x86/include/asm/irq_vectors.h` 解读编号。中断挂起、接收、处理程序返回分属不同时间点，不能用接收次数推算处理周期。

`kernelRetirement` 在本核 START 至 END 统计内核宏指令，以及单列的 SYSCALL、SYSRET 和 IRET。按最后一条微操作的成功提交归类。每行的 `commits` 是提交次数，`precedingCycles` 累计距前一条宏提交的核时钟间隔。首条从 START 算起，用户指令也更新前一提交点，同拍间隔为零。处理异常、停机、取指或等待更老操作都可能落入间隔，不能把它当作指令延迟或 PMU 内核周期。`repMovs` 和 `repStos` 覆盖带 REP 的字节与 64 位元素形式，`invalidate` 合并 INVLPG 和 INVPCID。其余未单列的内核宏指令归入 `other`。

`stac` 和 `clac` 记录内核成功提交的 AC 更新。只在相同 guest CPUID、启动与服务路径下比较这两项。关闭 SMAP 的 Linux 可能在同一地址执行替代 NOP，内核退休总数相同也不能证明执行了同样的指令。

`rdtsc`、`rdtscp`、`cpuid` 分开计数。`locked` 只覆盖带 LOCK 前缀的内存操作和内存 XCHG，不能用它计数全部同步操作。同核同窗的 `CPU_CLK_UNHALTED.PAUSE_INST` 减去 `pause` 行的提交次数，得到用户态 PAUSE 次数。旧结果没有这些行时，相应工作量仍在 `other` 中。用户态屏障不计入内核矩阵。

组件前端分别按 RDTSC、RDTSCP 的 17、22 个退休微码槽记账。宏指令退休、分配槽、从微码序列器交付的操作和实际占用的执行端口是不同量。命中已解码缓存时，微码退休数不要求与 `IDQ.MS_UOPS` 相等。

`phaseCycles` 和 `phaseEvents` 只汇总同一工作核上连续配对的调用。SYSCALL 和 SYSRET 各自按最后一条微操作定位，不能用宏指令内部的 CPL 变化代替。核对返回地址、CR3 页根和 FS 基址。异常、中断、观测到的切换或不匹配的返回打断配对。

| 行 | 相邻成功提交端点 |
|---|---|
| entry | 调用前最后一条用户指令到 SYSCALL |
| kernel | SYSCALL 到 SYSRET 前最后一条内核指令 |
| return | 上述内核指令到 SYSRET |
| resume | SYSRET 到返回地址的首条用户指令 |

两张矩阵均为 4 行 5 列，同一次调用只在返回地址的首条用户指令成功提交时累加一次。同拍提交的两个端点之间记零周期。四行 `elapsed` 之和从本核 `(end_tick - start_tick) / clock_period` 扣除后，余量含循环控制、边界和未配对区间。提交间隔可能包含上游等待和重叠执行，不能当作独立指令延迟。

- `phaseCycles` 的 `serialize` 取 Rename 的 SCOREBOARD，`recovery`、`resteer` 取 INT_MISC 的恢复和重新交付，`noExecutionStart` 为活动但没有执行动作启动的周期。当前提交边沿上的执行启动归下一段。原因可重叠，不能相加。
- `phaseEvents` 的 `redirects` 包含 `branch`、`unknownBranch` 及其他重定向。`machineClears` 计接受的机器清空，`clearEdges` 计合格分配停顿的上升沿，两者触发条件不同。

### 线程生命周期

显式请求 `timeline` 时才从详细核接管记录到本核 END，包含工作线程 START 前的活动。每核 START 快照保存前序，END 快照保存 START 至 END。两段各最多 1024 行，每行 10 列，原始值拼接、不作差分，按 `tick` 合并并保留核号和核内顺序。跨核同一 tick 不能确定先后。`kind=0` 是空行。CR3 和 FS 基址辅助区分进程、线程，寄存器和 PC 按有符号数保存，负地址加 2 的 64 次方还原。常规 x86-64 getpid 调用只计汇总。超过容量或无法无扰读取调用寄存器时，`dropped` 增加。用起值和终值减起值分别核查两段。

| kind | 观察点和使用条件 |
|---|---|
| 1、2 | 本核 START、END |
| 3、4、5 | SYSCALL、SYSRET、首条用户提交。RAX 在前两项分别是调用号和返回值，RDI、RSI、RDX、R8 可核对调用参数。5 也记录接管或异常返回后的首次用户提交 |
| 6、7、8、9、10 | IRET、其他用户故障、用户页故障、外部中断、调用配对中断。10 的 PC 是预期返回地址 |
| 11、12 | `wake_up_new_task` 的 RDI 为新任务，`__switch_to` 的 RDI、RSI 分别是换出和换入任务。按任务指针贯穿创建、首次调入和用户执行 |
| 13、14、15、16 | `try_to_wake_up` 的 RDI 为唤醒目标，`futex_wait_queue_me` 是进入等待路径，`futex_wake` 的 RDI 为用户地址，`ttwu_do_wakeup` 的 RSI 为目标。结合实际切出、唤醒处理和切入确定等待区间。尝试唤醒不保证目标执行 |

11 至 16 要求 CPU 端验证 `nokaslr`、内核版本、镜像中的宿主内核 notes 和所选符号相对偏移。实际地址见 `config.ini` 的 `marker_kernel_pcs`。空表只保留通用边界。函数入口的时刻取首条架构指令成功提交。调度参数按当前内核和 x86-64 调用约定解读。

1. 创建从 fork、clone 或 clone3 入口开始，按新任务指针寻找实际调入。结合首条用户提交、`sched_setaffinity` 的目标和返回值、工作线程 START 还原顺序。若由父线程代为绑核，按实际调用方和目标报告。
2. futex 等待先核对系统调用的用户地址和操作种类，`futex_wait_queue_me` 的参数是内核对象。结合目标任务指针检查等待方是否切出、唤醒处理是否到达、何时再次调入。单独的唤醒尝试或等待调用不足以证明已睡眠。
3. 首触从用户页故障到 IRET、原指令恢复提交核对同一地址空间和 PC。任务切换、丢失、未观测核或身份不明确造成的空缺保留未拆分状态。时间线只覆盖安装观察器的详细核。

## 有序指令与微码计数

STD、CLD 只更新 DF。读旧 DF、更新方向和掩码分别核对执行与槽位。只有方向改变才进入附加串行服务。重命名阶段若尚不能读旧值，仍由退休边界判断是否需要恢复。分配实际停顿时才产生恢复信号。序列器的有效工作和准备、发布阶段的串行阻塞分开累计。

64 位同权限远返回先按栈操作数和描述符完成实际检查。用户栈按调用方权限读取，隐式描述符查表使用管理态权限。段状态更新后在同一宏指令中间恢复时保留已退休的访存归属。最后的指令指针更新在 ROB 队首等待内部控制工作完成，期间不再读栈。该模型只校准用户态同级返回，未覆盖从特权级返回用户的完整服务。

浮点异常辅助在实际执行时识别，只有走到 ROB 队首且没有架构故障的 DIVSD 才申请服务。完成的商及待写回的 MXCSR 保留，年轻指令恢复一次。辅助、页故障、机器清空和方向变化分别统计。当前异常输入与微小结果的服务覆盖已屏蔽异常的标量路径。

[串服务](../doc/x86.md#串操作的选择与推进)在普通和反向路径按提交的实际进度累计 `INST_RETIRED.REP_ITERATION`，优化路径按完成的模板计。掩码模板包含无有效字节的内部访存槽，所以 `MEM_UOP_RETIRED.ANY` 可能超过真正的读写成员数。诊断的 `modelLoad`、`modelStore` 保留实际成员人口。

改变 DF 的 STD、CLD 在 ROB 队首推进额外的串行工作。忙周期按核心拍求并集。同一拍的序列器动作和前端微码交付不会重复花费一个忙周期，准备期间仅排队的年轻序列不占用序列器。

CPUID 按 [ISA 指令](../doc/commit.md#有序指令的来源和执行)计一个退休槽。各叶和子叶共用相同的时序规则，不额外计入内部访存、撤销或恢复。

[序列器](../../../src/cpu/o3/serial_service.hh)占用供给通路时覆盖该拍普通前端样本。每个可接收的计算拍记 `max(0, 分配宽度 − 实际交付)`，包括零交付拍。准备、端口欠账、恢复和尾部排空时缺口置零。只到上游的控制单位增加 MS 交付，不占 RAT。浮点辅助入口计入分配和退休。三个 `IDQ_BUBBLES` 事件共用一次采样。

各序列已接纳后取消的槽都进入撤销总量，与供给资格分开。`INT_MISC.UOP_DROPPING` 在每条序列首次取消时计一个槽。它近似边界包，可能漏掉其他丢弃，已经包含在撤销中。内部控制改向不增加架构分支退休。

`IDQ.MS_CYCLES_ANY` 和 `IDQ.MS_SWITCHES` 共享 MS 活跃且 IDQ 有交付的逐拍条件。前者累加周期，后者按 CMASK 1 的上升沿计数。同拍多来源只记一次，隔一拍或更多空拍后恢复交付才重新计边沿。查询停顿可以计入 `DECODE.MS_BUSY`，停顿期间不产生交付边沿。连续 REP 和恢复期间的微码切换仍为近似。

`IDQ.MS_UOPS` 看交付时是否由微码序列器供给。`UOPS_RETIRED.MS` 看退休时的指令形式。按[有序指令映射](../../../src/cpu/o3/ordering.hh)，PAUSE、LFENCE、MFENCE 分别贡献 6、4、2 个 MS 退休单位。即便由 DSB 供给，退休映射仍然生效。MFENCE 还贡献一个 `MEM_UOP_RETIRED.ANY`，这项[退休记账](../../../src/cpu/o3/core_stats.cc)不会产生额外的读写请求。

[串操作](../doc/x86.md#串操作的选择与推进)的微码入口、动态进度、内存动作和宏指令退休各有独立边界。观察启动间隔时，用同一长度、不同迭代次数的周期增量，同时检查起始计数、源和目的对齐、跨页次数、端口工作和等待。无效片段不访问地址。当前内部控制与执行动作没有覆盖硬件全部微码，模型 `IDQ.MS_UOPS`、`UOPS_RETIRED.SLOTS` 和端口计数不可用来反推真实微程序。

[编码识别](../../../src/arch/x86/insts/static_inst.hh)仅对 `F3 0F 1E F9` 启用此处的微码提示特例。`HINT_NOP` 仍只有一个无副作用的功能成员。[形式绑定](../../../src/arch/x86/spr.cc)给它 5 个 MS 交付单位和 5 个 IDQ 单位，执行请求一次 p6 服务，退休仍按原成员计。末字节为 `FA` 或 `FB` 的编码不适用这条规则。

## 方向、目标和恢复

退休方向和目标以实际退休的架构分支为总体。同一近返回同时发生方向和地址错误时只算一次。取指路径的查询数含错路，不能用它替代退休分母。[BPredUnit](../../../src/cpu/pred/bpred_unit.cc) 中的以下统计只用于检查模型。

- `indirectCommitted` 和 `indirectMispredicted` 在提交时计近间接跳转和调用及其中的错误，排除返回。`indirectSupplied` 与 `indirectSuppliedWrong` 进一步要求最后提供预测目标的是间接表。`indirectMissingBTB` 与这些来源可重叠。
- `returnMissingBTB` 计提交时历史未记 BTB 命中的返回，`returnSiteInstalls` 计正确 RAS 预测使缺失站点实际得到登记的次数。`bac.discoveredReturns` 计预译码反馈时仍需重新查询目标的返回。查询时点和提交时点的结果可以不同。

## 恢复区间

- `INT_MISC.RECOVERY_CYCLES` 逐线程累计活动期间实际发生的分配恢复停顿周期。排除纯前端改向、未知分支、普通微码执行和资源短缺。`INT_MISC.CLEARS_COUNT` 计恢复停顿的上升沿，同一线程重叠或相邻的恢复只计一次。`rename.iewWaitCycles` 与 `rename.mapRestoreWaitCycles` 分列内部等待，后者只计 IEW 已确认而映射仍不可见的时间。
- `INT_MISC.CLEAR_RESTEER_CYCLES` 从恢复解除计到 IEW 首次实收同线程新路径的已分配成员，含旁路。按重启序号下界排除幸存的旧指令。前端独立改向从接纳时开始计，未知分支和普通微码排除。区间跨窗只累加窗内有效周期。未到的终点保留未完成状态。
- `MACHINE_CLEARS.COUNT` 统计最终接纳的非分支重执行清空、缺页辅助、缺页和可屏蔽外部中断的入口及其匹配返回。`MEMORY_ORDERING` 只计普通写读违例，探测触发的清空单列 `snoop`，二者并集为 `orderingCandidates`。`SMC` 对应陈旧代码，浮点辅助归 `other`。
- 在 SPR 的 128 页首次写入对照中，匿名分配、零页写时复制和文件写时复制各发生 128 次缺页。扣除内存顺序和陈旧代码后，用户域与内核域清空中位数分别为 256 和 128，预写私有页对照均为零。模型把交付缺页时的两次清空归于辅助和异常入口。外部中断只在接受时计一次入口。推测翻译、脏位更新和已撤销的中断不计入口。
- 返回单独按退休时刻计数。同一硬件线程按嵌套顺序匹配，只有内核 `IRET` 的最后一个微操作成功退休且恢复原 PC 和用户态或内核态时才计一次。跨核迁移、改写返回地址或接管前的入口可能无法匹配。上述异常和中断计数不改变 `INT_MISC` 恢复信号或周期。混合负载还需核对页错、中断和其他清空来源。
- 例如第 20 拍解除，第 21 拍分配，第 23 拍 IEW 实收，第 24 拍首次获 IQ 授予。若期间一直活动，主项计 3 拍。[RecoveryStats](../../../src/cpu/o3/core_stats.cc) 的 `resteerToAllocation` 计 1 拍，`resteerToIssue` 计 4 拍。`firstAllocations`、`firstDeliveries`、`firstIssues` 记录到达终点的次数，`superseded`、`deliverySuperseded`、`issueSuperseded` 记录观察被覆盖的次数。`rename.recoveryFirstAllocationCycles` 从 Rename 看见截断开始，起点也不同。

## 访存与翻译

### 退休读延迟

`MEM_TRANS_RETIRED.eligible` 在需求读退休时计一次，排除预取、原子操作、端口 I/O 和无实际读的维护操作。首个 IQ 授予给出起点，重试保留它。LSQ 完成取值后，ROB 收到该次执行的完成通知给出终点。依赖指令可以先从旁路取值。存储转发使用携带内部数据的 `ReadReq`，与返回 `ReadResp` 的缓存访问共享终点。

`LOAD_LATENCY` 和 `LOAD_LATENCY_GT_n` 对有完整时间的读做严格大于比较。厂商阈值是 2 到 2048 的二次幂，其余细分点仅供诊断。缺起点、缺终点或时间逆序时增加 `missingTiming`，不能用其余读推算该窗口。模型不模拟 PEBS 随机选择。硬件只比较相同输入和相同核心组的阈值比例。存储样本事件 `STORE_SAMPLE` 单独按退休存储指令去重。

### 请求和页表遍历

4 KiB [取指翻译](../doc/translation.md)的 `ITLB_MISSES.protectionReleases` 只在实际选路时计数。它是模型内部诊断，不能直接与退休指令事件等同。对照 `ITLB_MISSES.STLB_HIT` 要包含投机取指，核对缺失位置则使用退休样本、目标页序列与分支历史。

| 对象 | 模型计数 | 容易混入的对象 |
|---|---|---|
| `LD_BLOCKS.ADDRESS_ALIAS` | [LSQ](../../../src/cpu/o3/lsq_unit.cc) 中，单片读因较老写地址未决而等待，虚拟页不同且页内字节重合，唤醒时确认物理字节范围分离 | 物理范围重叠不计。唤醒时无法取得写的物理地址，计入 `modelPhysicalUnknown` |
| `LD_BLOCKS.STORE_FORWARD` | [LSQ](../../../src/cpu/o3/lsq_unit.cc) 每次 Load 实际发射后的首次前递失败计一次。重新经过调度和地址服务后可再计 | 原请求唤醒、重复检查和包重试不重置资格。分别看 `distinctBlockedLoads`、`sqForwardChecksBlocked`、`bufferForwardChecksBlocked`、`publicationWaitCycles` 和 `publicationReissues` |
| `MEM_LOAD_RETIRED.L1_HIT` | 保留完整 Store 前递的退休命中代理。独立读取 `L1_OBSERVED_HIT`、`L1_HIT_NO_FORWARD` 和 `storeForward` | 完整前递可不发生 L1 阵列读。单写低半与缓存合并、双写完整供数、实际缓存命中要按供数事实区分 |
| 退休拆分读 | 先在一个读 µop 内汇合有效物理分片，所需分片全都确认命中才算该读命中。再在退休架构指令内对每个来源事件分别去重 | 一片命中、一片未确认，不能据此记整读命中。不同独立读 µop 可使同一架构指令满足不同事件。取消的旧请求不能提供新读的来源 |
| `BR_MISP_RETIRED.ALL_BRANCHES`、`MEM_LOAD_RETIRED.L1_MISS`、`MEM_LOAD_RETIRED.FB_HIT` | 在原退休事件成立处按提交时特权级累加 `_USER` 和 `_NONUSER` | 两项之和还原各自的总量。跨行读和多成员指令沿用原事件的归并规则，缺失来源另查对应的 `_GAP` |
| `WALK_COMPLETED` | [Walker](../doc/translation.md) 按实际结束的领头遍历计一次，区分取指、读、写、已知页型及故障 | 跟随请求各自检查权限与撤销，合并不多计遍历。取消服务与实际完成分列，PTE 访问和最终数据访问分列 |
| `DTLB_LOAD_MISSES.STLB_HIT`、`DTLB_STORE_MISSES.STLB_HIT` | 需求翻译在一级表缺失，实际查询共享表并命中。读写分列，跟随遍历的直接返回不会增加该计数 | 相邻页探测内部的查重、PTE 和叶项填入都不计作需求 STLB 命中或相邻数据行的硬件预取 |
| `DTLB_LOAD_MISSES.userHits`、`kernelHits` 与对应写侧分项 | 按判定命中时的 CPL 分类。包括独立的跟随查询命中 | 两项相加等于同方向的 `STLB_HIT`。相邻探测直接交付不计命中 |
| `MEM_INST_RETIRED.STLB_MISS_LOADS`、`STLB_MISS_STORES` | [开始遍历的片段](../../../src/arch/x86/pagetable_walker.cc)在[架构指令退休](../../../src/cpu/o3/core_stats.cc)时按方向去重。两个 `_USER` 分项只看退休时的 CPL 3 | `stlbLookupMiss*` 是查表缺失的退休指令。`stlbWalkFollower*` 是有跟随的退休指令。两种遍历身份的重叠见 `stlbWalkBoth*`。完成的推测遍历可以没有退休归属 |
| `DTLB_LOAD_MISSES.followerHits`、`joinedHits` | 前者为与遍历重叠、看到新叶项的独立读命中，已包含在 `STLB_HIT` 中。后者复用同拍有效叶项，不再计为独立探测 | 二者均为模型诊断。每个读保留独立权限检查。Walker 合并数按尝试计，不能与按退休指令去重的数量直接相减 |

[独立取行](../doc/load.md)按实际尝试计数，包含资源重试，不含同一安全域同物理行的合并，也不含只在队列等待的拍。计数前缀是 `lsq0.`。事件取 END 减 START，在途量分别读取两个端点。跨窗和撤销后回包均须满足

```text
addressReadAttempts = addressReadAccepted + addressReadLocalRejects + addressReadCacheRejects
addressReadLive(END) - addressReadLive(START) = addressReadAccepted - addressReadResponses
```

`addressReadCreditRejects` 属于本地拒绝，涵盖总额或分组额度不足。取行响应不提供操作数，也不产生一条额外的退休读。

[带锁操作之后的读](../doc/load.md)用 `lsq0.lockedReadAliasDeferrals` 计因已知带锁读地址重叠而放弃提前取值的检查。`lsq0.lockedReadLocalInvalidations` 是首次判失效中由同一线程写入触发的部分。`lsq0.lockedReadDisjointWrites` 记录每个仍有效的读遇到同一线程同一行且字节不重叠的写的次数。同一读可以计多次。`lockedReadValues` 按监听登记计，包含尚未取值的读。`lockedReadRemoteAfterValue` 是失效中已取值后遭异线程真实写的子集，含同一行探测已先标记重试的读。`commit.lockedValueReplays` 只含提交端主动重试，不计已被分支或其他顺序恢复撤销的读。

双写供数计入 `lsq0.dualHalfForwards`。单写低半的选择、缓存回复、选择到回复的实际等待分别计入 `halfWidthLoads`、`partialResponses`、`partialResponseCycles`。对应的普通读由两笔写完整供数，单写低半仍需缓存返回剩余字节。同一行非重叠字节读看 `{controller}sequencer.orderedStore.` 下的 `disjointReads`、`disjointHits` 和 `disjointFallbacks`，分别对应尝试、独立命中和复核失败后恢复有序服务。跨窗时发出和结束可以分属两窗。

退休读按物理分片保留本次查找和最终供数。失效重试清除旧尝试，同一微操作的有效分片都命中才算命中，任一分片未命中可判定未命中。每个事件在一条退休宏指令上最多计一次，已有肯定证据的事件不会因另一片缺测同时记缺口。使用各事件同名的 `_GAP` 检查未判定指令，保留原值，仅对应事件的正式偏差留空。`sourceIncompleteResponse`、`sourceUnobservedL1`、`sourceL2AssociationGap` 和 `sourceL3AssociationGap` 仍用于追查路径。

同核 L1I 供数明确跳过 LLC。合入私有填充的跟随读只记共享来源。自己的请求在 home 发生合并、升级或转发均有独立记录，合并或转发失败后由内存供数的请求保留未命中结果。直接对端转发和 home 先确认持有者再供数均不加入普通 `L3_HIT`。确认后由 home 供数记 `XSNP_NO_FWD`。

8457C stepping 8 上，64 行与 256 行的串行依赖读同次联采显示，干净对端直接转发和脏对端直接转发都计入退休 `XSNP_FWD`。模型按这两类供数的并集逐指令去重，任一分片确认直接转发即可排除该事件的缺口。干净供数的退休指令另记 `cleanPeer`。核外事务用 `SNOOP_HIT_WITH_FWD` 和 `SNOOP_HITM` 分辨干净与脏供数，读包延迟用 `readService` 的 `cleanPeer` 和 `dirtyPeer` 分开查看。

`{controller}sequencer.readService.` 按完成的独立可缓存数据读包计数，含投机和等待旧写地址时单独发出的提前取行，排除软件预取、页表遍历和独占读。`lsq0.addressReadAccepted` 与 `addressReadResponses` 可核对提前取行在端口上的进出，原需求仍需取得有效数据。不要把完成包数和退休加载相加。

`pageWalkService` 使用同一组路径，只计页表读。取指和数据 Walker 各自的 `pageTable` 分别记录端口接纳的读、应答、置 A 条件写和应答。数据侧另有置 D 条件写，合并置 A、D 的一次写计在置 D 项下。比较发送与应答须保留跨窗在途差。条件写收到回复后仍可能因表项已变化而重启遍历。

两组服务向量按 `l1d, l2, l1i, llc, cleanPeer, dirtyPeer, checkedHome, memory, memoryFallback, follower, unknown` 排列。`forwardCycles / forwardCount` 从接纳算到最终尝试首次发起 GETS 转发。`responseCycles / count` 和 `completionCycles / count` 从接纳分别算到私有端选中数据和 Sequencer 交付，直接交付时二者相同。均用同路径的窗口增量，分母为零时无均值。三段时间共享起点，不能相加。

未记录接纳时刻或无法判定路径的包进入 `unknown`。转发失败后确认从内存返回的请求仍有明确来源，单列为 `memoryFallback`。退休端用 `MEM_LOAD_RETIRED.terminalReasons` 核对设备旁路、本地访问和写转发等终止原因。同一宏指令可能有多个原因，按原因分别去重。

[MESIF](../../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm) 的独占读走写权限路径。
[Sequencer](../../../src/mem/ruby/system/Sequencer.cc) 在此请求自己的写回调中区分已安装命中、已就绪填充合并、冷填充和权限升级。
只有冷填充提供本地标签缺失证据。权限升级和合并单独记录，同一行的跟随请求不继承领头结果。
填充已就绪也不证明该读曾在就绪前加入，`FB_HIT` 沿用本请求在途观察和锁读提前取权的口径。

对普通读，`Dcache.l1FillFollowerRegistrations` 计新登记的跟随包，包含从已就绪、尚未安装的行直接供数的包。`Sequencer::registerReadFill` 只在登记时数据尚未就绪才给普通需求读标记这次在途命中。前者按包登记，后者还需按指令退休，两者相减无法普遍得到晚到读数。

[退休统计](../../../src/cpu/o3/core_stats.cc)对拆分请求还要求片段齐备且每个片段都标有 `fillHitBeforeReady`，再把各微操作的命中按或合并到一条退休指令。若同一请求的一段由 L1 命中、另一段命中在途填充，该请求本身不贡献 `MEM_LOAD_RETIRED.FB_HIT`。这种混合来源在 SPR 上如何映射到微操作仍未验证，不能直接用同名事件判断转发时序。

核外 RFO 在私有 L2 按完成的事务分两种方式核对。来源满足 `ANY_RESPONSE = L3_HIT + L3_MISS + grantOnly + unknownResponse`。只有协议确认升级、没有返回数据也没有稳定共享副本应答时才计 `grantOnly`。确认对端持有共享副本的无数据升级仍归入核外命中。升级期间收到新数据则以实际供数为准。`noDataResponse` 只表示没有观察到数据，可能和前几项重叠。

LLC 查找另按 `llcLookupHit`、`llcLookupMiss`、`llcLookupForwarded`、`llcLookupUpgrade`、`llcLookupUnknown` 分解同一总数。优先保留实际查找结果，无独立结果的对端直接供数和无数据升级单列。需求读没有升级项。两种分解都保留没有证据的缺口，不用其中一种补齐另一种，也不能据此推定硬件对无数据授权的计数方式。

每个方向取同一服务占用量 `n(t)`。一拍对 `WALK_ACTIVE` 贡献 `[n(t) ≥ 1]`，对 `WALK_PENDING` 贡献 `n(t)`，对 `WALK_PENDING_GE_k` 贡献 `[n(t) ≥ k]`。排队、跟随和槽位复用间隔单列。数据侧共四个槽，读侧同窗采齐时有 `PENDING = ACTIVE + GE_2 + GE_3 + GE_4`，`GE_5` 在该配置下应为零。缺少某个阈值时无法用这组数复算总量。

[请求类别](../../../src/mem/ruby/protocol/RubySlicc_Exports.sm)随请求传到私有控制器。普通写、提前取权和写预取都可能发出 GetX，不能从消息类型倒推退休操作。私有 L2 的容量替换满足 `modelAllReplacements = SILENT + NON_SILENT` 和 `NON_SILENT = modelCleanWritebacks + modelDirtyWritebacks`。home 在实际消费消息时计 IA，端点上仍在网络中的请求可跨窗。

## 流量、占用与时间

| 对象 | 读数含义 |
|---|---|
| ROB、共享 IQ | `occupiedSlots` 为端点物理槽数。IQ 的占用积分与观察拍数均包含跳拍补账 |
| IDQ | `sentUnits` 按发送单位，`sentOps`、`acceptedOps`、`cancelledOps` 按功能成员。`outstandingOps` 包含已发未确认成员 |
| 前端 | `IDQ_BUBBLES.CORE` 按[当拍供给通路](#有序指令与微码计数)计缺口。`IDQ_BUBBLES.CYCLES_0_UOPS_DELIV.CORE` 计缺口达到 6 的周期，`IDQ_BUBBLES.CYCLES_FE_WAS_OK` 计缺口为零的周期，含后端阻塞将缺口置零的情况 |
| 读完成 | `loadCompletionDelivered`、`loadCompletionCancelled` 按结果计。`loadCompletionBlockedCycles` 按受阻拍计，`loadCompletionLive` 是端点存量 |
| 写缓冲 | `storeBufferSent` 和 `storeBufferInFlight` 按行组。带 `Logical` 的对应项按逻辑写，一组可含多笔 |
| Home | `IA_MISS_DRD`、`IA_MISS_CRD`、`IA_MISS_RFO` 和受限的 PREFETCHW 观察各有准入条件。独占授予保留到确认 |
| M2M | `UNC_M2M_IMC_READS.ALL`、`UNC_M2M_IMC_WRITES.ALL` 计实际接纳，`rejected` 计拒绝尝试，`waitTicks` 包含端口重试等待，`contested` 包含已停等重试的其他队首 |
| 内存 | `rpqInserts` 按突发，`returnReservations` 按包。`rpqLive` 和 `returnLive` 为端点占用。`rpqEntryTicks` 和 `returnEntryTicks` 按位置乘 Tick 积分，两段可重叠 |

## 如何观察模拟器自身的工作

- `skippedCycles` 记录省去回调但计入核心时钟的拍数。协调核切窗时先结算截至当前拍之前的等待。
- `eventqInsertions`、`eventqRemovals`、`eventqCallbacks` 按需记录主队列操作。
- `network.switch_grants` 按逐跳获授的 flit 计。`network.switch_blocked_rounds` 计存在到期输入却没有提名的轮次，涵盖信用与次序限制。

## 非临时写的资源与发布

沿[核内写组](../doc/store.md#已提交的非临时写)看开组、封行、下发和回核，再沿[共享端发布](../doc/coherence.md#流式写的发布)看权限与内存确认。核心拍与 Ruby 拍分别结算。

`ntOpened`、六项 `ntSeal*` 的总和、`ntLineGroups` 和 `ntCompleted` 依次表示开组、封行、成功接纳和回核。相邻累计量之差对应开放、就绪含重试、在途三种存量。核对跨窗结果时保留两端的存量差。核内按核心拍累计各阶段驻留与占用。转入、发送、提交可在同拍受阻，三处计数不能直接相加。`ntFenceWaitCycles` 计排空等待，`ntFenceTailCycles` 只计发布应答已齐后的额外等待。

`ntWcSlotCycles` 和 `ntInFlightCycles` 在数量改变前和读取端点时按核心拍结算旧值，跨越停拍仍按实际间隔累计。部分行接纳后两种资源同时占用，不能相加当作总时间。起止的 `ntWcSlotsLive`、`ntInFlightLive` 记录跨窗存量。`ntResponseCycles` 按回核结算整笔时长。两端都没有在途项时，它应与窗口内的 `ntInFlightCycles` 相等。

接纳时按初态分别计 `ntAbsent`、`ntShared`、`ntHome`、`ntLocalRecall` 和 `ntRemoteRecall`。`ntInvTargets` 按排除写者后的实际目标计数。`ntFull`、`ntPartial` 在发布点统计，`ntReadMerge` 在发布时计 home 主动补读共享底本的部分行，`ntOwnerMerge` 在接纳时计需要独占者提供底值的部分行。其余部分行可在 home 使用有效备份，或无副本时带原始掩码交给 iMC 合并。跨窗相减前需核对未发布的请求。`ntWritebackBlocked` 计流式写后继因前组尚未收到内存确认而被挂起的次数。`ntPublishCycles` 和 `ntWritebackCycles` 分别累计接纳至发布、发布至内存确认的 Ruby 周期。`ntWritebacks` 按确认记账，可能跨过窗口边界。

## CHA 标签与数据受害

`UNC_CHA_TOR_INSERTS.IA` 和 `IA_MISS` 保留插槽总量。SPR 板将私有控制器 0 分给管理核，1 至 N 分给工作核。`modelWorkerIA` 与 `modelWorkerIAMiss` 在同一接纳处按请求方 ID 筛出工作核流量，包含工作核产生的内核请求和写回。它们适用于真机逐工作核来源求和，无法分解多个工作核各自的份额。未命中使用接纳前 LLC 和 SF 均无标签的判断。

两项前缀后的 `Data`、`Code`、`Rfo`、`Pte` 分别记录数据读、取指、取权（含 PREFETCHW）和页表读。`modelWorkerIA` 下另有 `ModifiedWB`、`CleanWB`、`CodeWB` 三个写回分项。相同写回只在接纳时计一次。流写、刷出和未分类请求仍进总量，不能假定所有分项之和都等于总量。TOR 占用和本地 DDR 去向等细项仍在插槽范围内统计。

`UNC_CHA_LLC_LOOKUP.*` 按实际探查的请求类型、归属、发起方和探查前 SF 与数据标签计数。容量替换后继续处理同一个请求，保留一次标签查询。若请求真正重新进入 home，则重新计数。资源不足等待、同址阻塞、失效应答和重复检查不重复记数。当前拓扑只有本地 CPU 发起，多个本地和总量筛选可得到同一数值。软件预取、硬件预取、取权预取与普通请求沿用原始访问原因。

`UNC_CHA_LLC_VICTIMS.*` 只在为填充分配数据路的成功替换上采样。脏行按 M，干净共享行按 S，其余有效独占行按 E。SF 独立替换、失效、显式冲刷和无效占位排除。远端、多插槽流量、I/O 和 F 状态不在验证范围内。

## iMC 命令和读写占用

`UNC_CHA_IMC_WRITES_COUNT.*` 在 home 发出内存写时分类。`UNC_M2M_IMC_READS.*` 和 `UNC_M2M_IMC_WRITES.*` 按共享接口实际接纳请求计，重试一次成功只计一次。四个接口各管理两个通道，每通道两个子通道。写的 FULL 与 PARTIAL 按离开 home 的有效字节区分。已在 home 合并的写计 FULL。iMC 内部的部分行补读可以产生额外读 CAS 和 RDB 分配，无独立 M2M 读和 RPQ 入口。CHA、M2M 及其 CMS 在当前配置共享网格时钟，端点频率按每个设备的采样时长分别归一。

`UNC_M_*` 由每个 DDR5 子通道的 MemCtrl 发布。控制器序号为 `2 × iMC + PCH`。
DCLK 和 HCLK 每对取一次。按 PCH 选择的读写队列项各取八个控制器，命令总数取十六个。
每次采样只包含已经到达发令时刻的 ACT、显式 PRE 和读写 CAS。读写 CAS 按命令是否携带自动关行分组，普通读和写入缺字节引起的补读分开。SPR 的 DDR5 模型采用 64 B 突发和关闭行策略。`RD_REG`、`RD_UNDERFILL` 和 `WR_NONPRE` 不含自动关行，不能用这些量代替所有普通读、补读和写。

RPQ 按实际需要读内存的上游突发计，WPQ 排除合并写。两者占用在 HCLK 边沿累加，截止实际 CAS 发出，窗口内尚未发令的项也贡献占用。
`returnReservations` 记录调度选中后的容量预留，多个突发共用一个响应槽。RDB 在首条读 CAS 发出时插入，至响应接收或补读数据交给 WPQ 时释放。阻塞重试期间继续占用。每个 iMC 两个子通道共用活动积分，`OCCUPANCY` 为项数积分，`NOT_EMPTY` 与同编码的 `NE` 只计任一方占用的时钟并集。每项只从 PCH0 读一次。
`rpqEntryTicks` 保留原始 tick 面积，可独立核对起止边沿。
控制器采样域按本机时钟和压力对照选择，硬件内部入队点仍属模型假设。

## 需求读与返回

- `L1D_PEND_MISS.PENDING` 在每个核心拍积分仍占填充信用的需求读。页表读取也计。预取信用由首次需求接入开始计数，私有 L2 读传回时结束。相同行的等待者数量与占用信用数分开。
- `FB_FULL` 统计需求请求等不到填充容量的周期并集。提前取权只有在对应写已获退休授权且仍然受阻时才计入。只取权限的提示和同时申请数据的提示都引用源写的退休时刻。冷行上即使不主动要求私有数据也可能需要填充信用。只有未授权提示受阻的周期另记 `Dcache.dataFillPrepareOnlyWaitCycles`。`FB_FULL_PERIODS` 计这段等待的上升沿。私有读进入返回段时总信用可用。分组位置要等数据到达，在有序复用时还需等该组前序位置归还。同拍归还与重新占用之间没有空闲周期时，等待保持连续。`fillOccupancy` 只计信用。
- `Dcache.dataFillReadyEntryCycles` 对已就绪且未释放的记录数积分。`dataFillInstallBlocked` 统计申请安装带宽被拒的次数。`dataFillInstallServiceCycles` 则累计授予拍至末拍之前的实际传输周期，按窗口截断，撤销时停止。整行一拍装入贡献 0。它不依赖控制器在这段时间检查了几次。
- [MESIF 的接纳检查](../../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm)把因 L2 无空闲填充项、核外读窗口满或私有读无法预约而被拒的需求与软件预取按控制器拍去重，作为 `L2_STALLS` 代理。`l2DemandFillBlockedCycles` 只计实际检查填充项且失败的周期。先被核外读窗口拒绝的请求尚未检查填充项，不会增加这个子集。未重试的拍和已经获准的排队等待不计入该代理。重试次数和预约延迟之和都可能超过窗口周期，不能直接代替它。L1 与 L2 可有不同请求同拍受阻，两个事件不相加。
- `Dcache.privateReadIssueWaitCycles` 记录 L1 在选牺牲行前因单边读通道超前而等待的拍数，含写回填及预取，按拍去重。此时尚未请求 L2 预约或占有新填充项。它与已到达 L2 的其他请求可能时间重叠。该归因是模型假设，不能用两类计数的差额代替硬件事件。
- 在 MESIF 的单线程 Marker 窗中，私有 Dcache 的 `DemandReadFill` 探针只通知有无需求读填充的变化。CPU 先结算旧区间，再更新新值。处于运行态时，`CYCLE_ACTIVITY.CYCLES_L1D_MISS` 统计这些忙周期，`STALLS_L1D_MISS` 统计其中没有执行动作的周期。检查前者与 `PENDING_CYCLES` 的关系时须排除停机区间。无该探针时沿用请求包范围。`modelPacketL1MissCycles` 始终保留从确认 L1 未命中到请求包返回的旧范围。
- 在 MESIF 中区分 LLC 标记查找未命中、[home 开始等待内存](../../../src/mem/ruby/structures/CacheMemory.cc)和请求核获知缺失。仅由对端供数的读不会进入后两层。探查失败转向内存或合入内存请求时，分别以转向或合入的时刻为 home 边界。前两种起点对应的无执行动作周期并集见 `modelLlcLookupStalls` 和 `modelHomeReadStalls`。
- 协议没有单发缺失通知包。记私有 L2 发出时刻为 S，home 登记内存等待的时刻为 H。估计请求核获知时刻为 `H + max(0, H − S) + Q`。第二项用去程近似回程。Q 为本次实际发往内存目录前的额外查询时间，初始需求读缺失用 18 个核外拍折算到 tick，转向和合并取零。镜像回程只影响计数，查询本身计入访存时序。没有私有 L2 发出时刻的包只进入 home 层，计入 `modelMissingL2Send`。如果数据先返回，之后不再出现该包的通知。
- `CYCLE_ACTIVITY.STALLS_L3_MISS` 从估计通知到达算到需求读包交付，统计至少一笔在途且没有执行动作的周期。跨过通知时刻的跳拍区间只取后半段。同核多笔重叠只计一次。`modelHomeReadCycles`、`modelKnownReadCycles` 分别是两个起点下未加执行条件的周期并集。`outstandingL3Misses` 是端点已可见的包数。`OFFCORE_REQUESTS_OUTSTANDING.L3_MISS_DEMAND_DATA_RD` 使用相同通知假设，按核外事务逐笔积分，到私有 L2 回包为止，合并方式和终点均不同。
- `CYCLES_MEM_ANY` 用需求负载在途的并集。按优先级分成等待已接纳包、无在途包但有翻译、其他 LSQ 负载阶段，分别见 `admittedLoadCycles`、`translationWithoutPacket`、`localLoadCycles`。这些阶段可被其他负载覆盖。三个诊断量相加等于并集，不能据此反推每笔访问的延迟。
