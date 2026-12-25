# 模型观测与资源收支

[配置入口](README.md) · [事件表](../../../configs/spr/events.yaml) · [选择器与读数](events.md) · [ROI 与观测边界](../doc/roi.md) · [整机总览](../doc/README.md)

先确定计数的对象，再看动作发生在哪一拍。投机动作按发生时刻归窗，后续撤销不回扣。退休类只计成功退休的对象。一条跨窗指令可以在窗前取得端口、在窗内启动、在窗后退休。私有项与共享项各用哪个窗口，见[多核窗口怎样组合](../doc/roi.md#多核窗口怎样组合)。

## 诊断总项与明细

| 观察对象 | 计数关系 |
|---|---|
| IQ 拒绝 | `iqMathOnlyRejects` 与 `iqStoreAddressOnlyRejects` 都包含在 `iqOtherRejects` 中，不能再加到总项上 |
| 锁后普通读 | 只取行、监听登记、地址订阅、同址推迟、首次失效和提交重试处于不同阶段。一个登记可多次等待或被其他恢复撤销 |
| 普通写 | `storeBufferOffloaded` 按逻辑写，`storeBufferSplitStores` 是其中同页跨行的部分。发送按逻辑写与行包分列，合并次数单列。跨页直接写另计 `splitPageStoreServices` |
| MXCSR | `mxcsrReplays` 属于 `mxcsrChecks`，一次核验可能导致重试。`modelMxcsrStores` 按退休状态写计 |
| REP | `repOrdinaryElements` 和 `repProgressElements` 分别记录普通路径与显式进度路径的元素，互斥。`repProgressUpdates` 按更新次数 |
| 页表服务 | 请求、查找授权、端口拒绝、累计等待周期和完成遍历分列。一笔请求可以重查，一次遍历可以发出多笔请求 |
| L1 填充 | 非空深度按 1 至 16 项及至少 17 项分档，非空周期只计一次，项周期按占用积分。`detachedOnlyPending` 只计首次普通消费者登记前的部分，不能再加到 `detachedReadPending` |

## 与 `114a5ef83d` 对照

跨版本先核对 [events.yaml](../../../configs/spr/events.yaml) 的计数对象、时点与单位。以下同名项的计数条件已经变化，比较时按版本分列。

| 项目 | 当前计数条件 |
|---|---|
| `stackEngine.branchCheckpoints`、`stackEngine.branchRestores` | [栈引擎](../doc/rename.md#栈地址怎样跨过一次分支)按接纳的控制指令记恢复边界。恢复时，保留边界仍为持有 ROB 名额的控制指令才计入后者。两项都不能推算实际复制的 RSP 快照数 |
| `resultForwarding.lateSources` | 写回后绑定的标量物理来源按实际片段计数。只有一个片段时，预测和实际读取共用一次绑定 |
| `sharedIQ.executionFenceBlocked` | 选择时实际遇到较老栅栏才计。单线程扫描可以在首个受阻者处停止，整轮已知受阻时可以免查。由此无法反推所有受阻动作数或受阻拍数 |
| `Dcache.dataFillInstallServiceCycles` | 按窗口内实际传输时间积分，撤销时停止。控制器的检查次数与传输时长分开 |

新增的 `rename.immediateFlagActions`、`sharedIQ.loadHintGrants` 和 `sharedIQ.secondLoadHintGrants` 仅用于诊断。前者计 Rename 接纳的整数先发、标志仍需调度的更新，包括随后被撤销的工作。后两项计实际授予。未采集的诊断项应保留为缺失，不能用零补齐。

## 从端口授予到执行启动

以[提前唤醒的 IMUL](../doc/scheduler.md#为什么允许提前唤醒)为例。下表用假设的核心拍说明同一条乘法各项计数何时增加。

| 拍 | 实际动作 | dev 记账 |
|---|---|---|
| 104 | 预测读可用，乘法取得一个端口 | 对应端口加 1，尚未启动 |
| 105 | 读点缺少真实值，保留 IQ 和已耗服务 | `sharedIQ.actionReadMisses` 加 1，执行启动加 0 |
| 112 | 读写回，乘法重新获准并启动 | 端口和 `sharedIQ.actionRegrants` 各加 1，执行启动加 1，IEW 不重复交付 |
| 以后 | 若乘法被撤销 | 保留两次授予和一次启动，乘法没有退休槽和退休指令 |

`sharedIQ.instsIssued` 记录调度器实际发射槽，`iew.numSquashedInsts` 记录执行时跳过的撤销成员，均与 IEW 实收单位分开。

`sharedIQ.loadHintGrants` 只统计由需求读提示取得的整数端口。`secondLoadHintGrants` 是其中落在第二个提示边沿的子集。两者均在授予时计数。第二拍可能选中另一名直接消费者。未授予的提示不计入。固定期限结果由发布点直接唤醒。跨越窗口或包含其他显式动作时，不能把读点失约与重授总数逐笔配对。

若第 105 拍就能取得真实值，启动归第 105 拍，端口仍归第 104 拍。若 START 落在两者之间，窗内可以只有启动。单条动作未启动也不能证明线程当拍停顿，还要检查该线程其他动作。

## 前端、分配、执行和退休

| 模型事件或诊断 | 产生者与单位 | 触发及重复条件 |
|---|---|---|
| `IDQ.MITE_UOPS`、`IDQ.DSB_UOPS`、`IDQ.MS_UOPS` | 来源向 IDQ 交付的单位 | 按当拍实际接纳量分来源计，跨拍只计本拍新增量。等待、拒收和 Rename 确认不再加数 |
| `ICACHE_TAG.STALLS` | [Fetch](../../../src/cpu/o3/frontend_fetch.cc) 的标签等待代理 | 组件前端取活跃未撤销请求的已确认 L1I 缺失区间，与无译码背压时的需求翻译等待取并集。保留 `fetch.modelMissToResponseCycles` 和 `fetch.demandTranslationWaitCycles` 两个分量，前者含前瞻。该并集可能包含已恢复供给的周期 |
| `ICACHE_DATA.STALLS` | 需求侧已知缺失且译码未背压的周期 | 首次确认缺失到回包期间有当前字节需求才计。多个请求同拍只计一次。与标签等待可以重叠 |
| `L2_RQSTS.CODE_RD_HIT` | MESIF 私有控制器发起取指的 L2 命中服务 | 以 L2 实际驻留为准。L1D 提供更新的字节时，同一请求仍可在 L2 查到标签。L1I 直接命中、只在 L1D 保留或仅等待已有服务时无新命中 |
| `UOPS_ISSUED.ratSlots`、`ratGroups`、`ratBypassSlots` | Rename 分配槽、正成本分配组、其中旁路槽 | 分配成立时记录。旁路是分项，不能与总槽相加 |
| `UOPS_ISSUED.ANY`、`UOPS_ISSUED.CYCLES` | IEW 交付单位和有交付的线程周期 | 组内首次合格接收时记应计单位，跨拍不重收。同拍至少一次计一个周期，IQ 重发另查 `iqReissues` |
| `UOPS_DISPATCHED.PORT_*` | 执行资源实际消耗的端口授予 | 每次按实际端口计，包含读点失败和重新授予。只探测未获准时计 0，未知端口不分摊 |
| `UOPS_EXECUTED.THREAD` | 执行动作启动次数 | 满足该动作的实际启动条件才计。提前授予、独立结果到期与最终写回都不额外增加启动数 |
| `UOPS_EXECUTED.CYCLES_GE_*`、`UOPS_EXECUTED.STALLS` | 执行启动对应的线程周期 | 同一线程当拍启动数达到阈值就给该阈值加 1。活动线程启动数为 0 记一次 STALLS。阈值彼此包含 |
| `UOPS_RETIRED.SLOTS` | Commit 退休槽 | 退休组最后一个成员提交时一次性记该组退休槽，不能由分配槽或端口数换算 |
| `INST_RETIRED.ANY` | Commit 架构指令 | 一条指令完成退休计一次。功能成员、物理分片、重试和中间进度不增发退休指令 |
| `commitStats0.numUserInsts` | [Commit](../../../src/cpu/o3/commit.cc) 在计架构指令时检查用户态 | 同核同窗用 `INST_RETIRED.ANY` 减去此项得到非用户态指令数。跨特权级指令按退休计数时的模式归类 |

[IEW 交付](../../../src/cpu/o3/iew.cc)包括有独立分配成本的单成员直接交付，如 NOP、消除移动、清零、Rename 独立结果和符合条件的直接跳转。吸收的栈调整、辅助操作和共享组内的旁路不单独计。[FUPool](../../../src/cpu/o3/fu_pool.cc) 获得实际端口时调用 `recordPortGrant`。[执行资源](../../../src/cpu/o3/int_execution.cc)或 [IQ](../../../src/cpu/o3/inst_queue.cc) 在启动时调用 [recordExecutionStart](../../../src/cpu/o3/tma_stats.cc)。单个动作含多项独立计算时，第一次实际锁存才启动，补读其余输入不重复启动。

## Linux 系统服务

显式选择 `{core}linuxService.` 下的[模型统计](../../../configs/spr/events.yaml)后，[观察器](../../../src/cpu/o3/probe/linux_service.cc) 监听 [Commit](../../../src/cpu/o3/commit.cc) 的成功提交和内核入口。各项用 `mode=end` 取终值，按 `labels` 读列。本核 START 之前的线程启动可能已经写入时间线，不能再扣除起始快照。

### 系统调用与故障

`calls` 记录本核 START 到 END 的系统调用和异常。先检查 `entered = matched + incomplete` 和 `sysret = matched + unpairedSysret`。两边均完整时才对完整调用数求平均。IRET 另记。用户页故障是用户故障的子集，内部 ReExec 重试不算故障。短循环用无调用对照核对业务指令和调用总增量，预热不进入正式计数。

提供调度符号时，`calls` 还按下表 11 至 16 的顺序给出 `newTask`、`switch`、`tryWake`、`futexWait`、`futexWake` 和 `wake`。它们只统计本核窗口内的函数入口，独立于时间线容量。未提供符号时省略这六列。核对顺序、等待区间和唤醒对象仍需完整的时间线。

`interruptVectors` 在实际接收外部中断时按向量号计数，`vector0` 至 `vector255` 与 `nonX86` 之和等于 `calls` 的 `interrupt`。按该 guest 内核的 `arch/x86/include/asm/irq_vectors.h` 解读编号。中断挂起、接收、处理程序返回分属不同时间点，不能用接收次数推算处理周期。

`kernelRetirement` 在本核 START 至 END 统计内核宏指令，以及单列的 SYSCALL、SYSRET 和 IRET。按最后一条微操作的成功提交归类。每行的 `commits` 是提交次数，`precedingCycles` 累计距前一条宏提交的核时钟间隔。首条从 START 算起，用户指令也更新前一提交点，同拍间隔为零。处理异常、停机、取指或等待更老操作都可能落入间隔，不能把它当作指令延迟或 PMU 内核周期。`repMovs` 和 `repStos` 覆盖带 REP 的字节与 64 位元素形式，`invalidate` 合并 INVLPG 和 INVPCID。其余未单列的内核宏指令归入 `other`。

`stac` 和 `clac` 记录内核成功提交的 AC 更新。只在相同 guest CPUID、启动与服务路径下比较这两项。关闭 SMAP 的 Linux 可能在同一地址执行替代 NOP，内核退休总数相同也不能证明执行了同样的指令。

`rdtsc`、`rdtscp`、`cpuid` 分开计数。`locked` 只覆盖带 LOCK 前缀的内存操作和内存 XCHG，不能用它计数全部同步操作。旧结果没有这些行时，相应工作量仍在 `other` 中。用户态屏障不计入内核矩阵。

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

`timeline` 从详细核接管记录到本核 END，包含工作线程 START 前的活动。每核 START 快照保存前序，END 快照保存 START 至 END。两段各最多 1024 行，每行 10 列，原始值拼接、不作差分，按 `tick` 合并并保留核号和核内顺序。跨核同一 tick 不能确定先后。`kind=0` 是空行。CR3 和 FS 基址辅助区分进程、线程，寄存器和 PC 按有符号数保存，负地址加 2 的 64 次方还原。常规 x86-64 getpid 调用只计汇总。超过容量或无法无扰读取调用寄存器时，`dropped` 增加。用起值和终值减起值分别核查两段。历史单段记录在 END 含前序，检查 START 标记所在的快照，避免重复拼接。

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

`IDQ.MS_UOPS` 看交付时是否由微码序列器供给。`UOPS_RETIRED.MS` 看退休时的指令形式。按[有序指令映射](../../../src/cpu/o3/ordering.hh)，PAUSE、LFENCE、MFENCE 分别贡献 6、4、2 个 MS 退休单位。即便由 DSB 供给，退休映射仍然生效。MFENCE 还贡献一个 `MEM_UOP_RETIRED.ANY`，这项[退休记账](../../../src/cpu/o3/tma_stats.cc)不会产生额外的读写请求。

[串操作](../doc/x86.md#串操作的选择与推进)的微码入口、动态进度、内存动作和宏指令退休各有独立边界。观察启动间隔时，用同一长度、不同迭代次数的周期增量，同时检查起始计数、源和目的对齐、跨页次数、端口工作和等待。无效片段不访问地址。当前内部控制与执行动作没有覆盖硬件全部微码，模型 `IDQ.MS_UOPS`、`UOPS_RETIRED.SLOTS` 和端口计数不可用来反推真实微程序。

[编码识别](../../../src/arch/x86/insts/static_inst.hh)仅对 `F3 0F 1E F9` 启用此处的微码提示特例。`HINT_NOP` 仍只有一个无副作用的功能成员。[形式绑定](../../../src/arch/x86/spr.cc)给它 5 个 MS 交付单位和 5 个 IDQ 单位，执行请求一次 p6 服务，退休仍按原成员计。末字节为 `FA` 或 `FB` 的编码不适用这条规则。

## 方向、目标和恢复

退休方向和目标以实际退休的架构分支为总体。同一近返回同时发生方向和地址错误时只算一次。取指路径的查询数含错路，不能用它替代退休分母。[BPredUnit](../../../src/cpu/pred/bpred_unit.cc) 中的以下统计只用于检查模型。

- `indirectCommitted` 和 `indirectMispredicted` 在提交时计近间接跳转和调用及其中的错误，排除返回。`indirectSupplied` 与 `indirectSuppliedWrong` 进一步要求最后提供预测目标的是间接表。`indirectMissingBTB` 与这些来源可重叠。
- `returnMissingBTB` 计提交时历史未记 BTB 命中的返回，`returnSiteInstalls` 计正确 RAS 预测使缺失站点实际得到登记的次数。`bac.discoveredReturns` 计预译码反馈时仍需重新查询目标的返回。查询时点和提交时点的结果可以不同。

## 恢复区间

- `INT_MISC.RECOVERY_CYCLES` 按活动线程计合格恢复使分配器实际停顿的周期。单纯前端改向、未知分支、微码和普通资源短缺不触发该信号。`INT_MISC.CLEARS_COUNT` 只计信号从无到有，连续停顿期间再次改向不自动产生第二次上升沿。 `rename.iewWaitCycles` 与 `rename.mapRestoreWaitCycles` 是内部等待原因，后一项仅计 IEW 已确认而映射尚未可见的时间。
- `INT_MISC.CLEAR_RESTEER_CYCLES` 从恢复解除计到同线程新路径首次合格 IEW 交付。用重启序号下界排除幸存的旧指令，交付资格沿用 issued。首项即使绕过 IQ 也可以结束区间。记录首分配、首 IQ 授予和重定向覆盖，未到的终点保留未完成状态。区间跨窗只累加窗内经过的有效周期。前端独立改向从接纳时开始记重启区间，未知分支和微码不计入该区间。
- 例如第 20 拍解除，第 21 拍分配，第 23 拍 IEW 实收，第 24 拍首次获 IQ 授予。若期间一直活动，主项计 3 拍。[RecoveryStats](../../../src/cpu/o3/tma_stats.cc) 的 `resteerToAllocation` 计 1 拍，`resteerToIssue` 计 4 拍。`firstAllocations`、`firstDeliveries`、`firstIssues` 记录到达终点的次数，`superseded`、`deliverySuperseded`、`issueSuperseded` 记录观察被覆盖的次数。`rename.recoveryFirstAllocationCycles` 从 Rename 看见截断开始，起点也不同。

## 访存与翻译

4 KiB [取指翻译](../doc/translation.md)的 `ITLB_MISSES.protectionReleases` 只在实际选路时计数。它是模型内部诊断，不能直接与退休指令事件等同。对照 `ITLB_MISSES.STLB_HIT` 要包含投机取指，核对缺失位置则使用退休样本、目标页序列与分支历史。

| 对象 | dev 计数 | 容易混入的对象 |
|---|---|---|
| `LD_BLOCKS.STORE_FORWARD` | [LSQ](../../../src/cpu/o3/lsq_unit.cc) 每次 Load 实际发射后的首次前递失败计一次。重新经过调度和地址服务后可再计 | 原请求唤醒、重复检查和包重试不重置资格。分别看 `distinctBlockedLoads`、`sqForwardChecksBlocked`、`bufferForwardChecksBlocked`、`publicationWaitCycles` 和 `publicationReissues` |
| `MEM_LOAD_RETIRED.L1_HIT` | 保留完整 Store 前递的退休命中代理。独立读取 `L1_OBSERVED_HIT`、`L1_HIT_NO_FORWARD` 和 `storeForward` | 完整前递可不发生 L1 阵列读。单写低半与缓存合并、双写完整供数、实际缓存命中要按供数事实区分 |
| 退休拆分读 | 先在一个读 µop 内汇合有效物理分片，所需分片全都确认命中才算该读命中。再在退休架构指令内对每个来源事件分别去重 | 一片命中、一片未确认，不能据此记整读命中。不同独立读 µop 可使同一架构指令满足不同事件。取消的旧请求不能提供新读的来源 |
| `WALK_COMPLETED` | [Walker](../doc/translation.md) 按实际结束的领头遍历计一次，区分取指、读、写、已知页型及故障 | 跟随请求各自检查权限与撤销，合并不多计遍历。取消服务与实际完成分列，PTE 访问和最终数据访问分列 |
| `DTLB_LOAD_MISSES.STLB_HIT`、`DTLB_STORE_MISSES.STLB_HIT` | 需求翻译在一级表缺失，实际查询共享表并命中。读写分列，跟随遍历的直接返回不会增加该计数 | 相邻页探测单列在 `adjacentPage`，内部的查重、PTE 和叶项填入都不计作需求 STLB 命中或相邻数据行的硬件预取 |
| `MEM_INST_RETIRED.STLB_MISS_LOADS`、`STLB_MISS_STORES` | [开始遍历的片段](../../../src/arch/x86/pagetable_walker.cc)在[架构指令退休](../../../src/cpu/o3/tma_stats.cc)时按方向去重 | `stlbLookupMiss*` 是查表缺失的退休指令。`stlbWalkFollower*` 是有跟随的退休指令。两种遍历身份的重叠见 `stlbWalkBoth*`。完成的推测遍历可以没有退休归属 |
| `DTLB_LOAD_MISSES.followerHits`、`joinedHits` | 前者为与遍历重叠、看到新叶项的独立读命中，已包含在 `STLB_HIT` 中。后者复用同拍有效叶项，不再计为独立探测 | 二者均为模型诊断。每个读保留独立权限检查。Walker 合并数按尝试计，不能与按退休指令去重的数量直接相减 |

[独立取行](../doc/load.md)按实际尝试计数，包含资源重试，不含同一安全域同物理行的合并，也不含只在队列等待的拍。计数前缀是 `lsq0.`。事件取 END 减 START，在途量分别读取两个端点。跨窗和撤销后回包均须满足

```text
addressReadAttempts = addressReadAccepted + addressReadLocalRejects + addressReadCacheRejects
addressReadLive(END) - addressReadLive(START) = addressReadAccepted - addressReadResponses
```

`addressReadCreditRejects` 属于本地拒绝，涵盖总额或分组额度不足。取行响应不提供操作数，也不产生一条额外的退休读。

[带锁操作之后的读](../doc/load.md)用 `lsq0.lockedReadAliasDeferrals` 计因已知带锁读地址重叠而放弃提前取值的检查。`lsq0.lockedReadLocalInvalidations` 是首次判失效中由同一线程写入触发的部分。`lsq0.lockedReadDisjointWrites` 记录每个仍有效的读遇到同一线程同一行且字节不重叠的写的次数。同一读可以计多次。`lockedReadValues` 按监听登记计，包含尚未取值的读。`lockedReadRemoteAfterValue` 是失效中已取值后遭异线程真实写的子集，含同一行探测已先标记重试的读。`commit.lockedValueReplays` 只含提交端主动重试，不计已被分支或其他顺序恢复撤销的读。

双写供数看 `lsq0.dualHalfForwards` 和 `lsq0.dualHalfServiceCycles`，分别记录合格服务次数和累计拍数。对应的普通读由两笔写完整供数，单写低半仍需缓存返回剩余字节。同一行非重叠字节读看 `{controller}sequencer.orderedStore.` 下的 `disjointReads`、`disjointHits` 和 `disjointFallbacks`，分别对应尝试、独立命中和复核失败后恢复有序服务。跨窗时发出和结束可以分属两窗。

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

[退休统计](../../../src/cpu/o3/tma_stats.cc)对拆分请求还要求片段齐备且每个片段都标有 `fillHitBeforeReady`，再把各微操作的命中按或合并到一条退休指令。若同一请求的一段由 L1 命中、另一段命中在途填充，该请求本身不贡献 `MEM_LOAD_RETIRED.FB_HIT`。这种混合来源在 SPR 上如何映射到微操作仍未验证，不能直接用同名事件判断转发时序。

核外 RFO 在私有 L2 按完成的事务分两种方式核对。来源满足 `ANY_RESPONSE = L3_HIT + L3_MISS + grantOnly + unknownResponse`。只有协议确认升级、没有返回数据也没有稳定共享副本应答时才计 `grantOnly`。确认对端持有共享副本的无数据升级仍归入核外命中。升级期间收到新数据则以实际供数为准。`noDataResponse` 只表示没有观察到数据，可能和前几项重叠。

LLC 查找另按 `llcLookupHit`、`llcLookupMiss`、`llcLookupForwarded`、`llcLookupUpgrade`、`llcLookupUnknown` 分解同一总数。优先保留实际查找结果，无独立结果的对端直接供数和无数据升级单列。需求读没有升级项。两种分解都保留没有证据的缺口，不用其中一种补齐另一种，也不能据此推定硬件对无数据授权的计数方式。

每个方向取同一服务占用量 `n(t)`。一拍对 `WALK_ACTIVE` 贡献 `[n(t) ≥ 1]`，对 `WALK_PENDING` 贡献 `n(t)`，对 `WALK_PENDING_GE_k` 贡献 `[n(t) ≥ k]`。排队、跟随和槽位复用间隔单列。数据侧共四个槽，读侧同窗采齐时有 `PENDING = ACTIVE + GE_2 + GE_3 + GE_4`，`GE_5` 在该配置下应为零。缺少某个阈值时无法用这组数复算总量。

[请求类别](../../../src/mem/ruby/protocol/RubySlicc_Exports.sm)随请求传到私有控制器。普通写、提前取权和写预取都可能发出 GetX，不能从消息类型倒推退休操作。私有 L2 的容量替换满足 `modelAllReplacements = SILENT + NON_SILENT` 和 `NON_SILENT = modelCleanWritebacks + modelDirtyWritebacks`。home 在实际消费消息时计 IA，端点上仍在网络中的请求可跨窗。

## 跨窗资源收支

下表各流量均取同一窗口增量，右侧为期末占用减期初占用，可为负。工作核统计省略 `{core}` 前缀。

| 资源和单位 | 净流量 | 对应占用变化 |
|---|---|---|
| `rob` 与 `sharedIQ`，各自按槽 | `reservedSlots − releasedSlots` | 各自的 `occupiedSlots`，在途预留转驻留不重复占用 |
| `frontend.idq`，功能成员 | `enqueuedOps − acceptedOps − cancelledOps` | `outstandingOps`，包括已发未确认。另看供给单位 `sentUnits` |
| `lsq` 共享读完成服务，结果 | `loadCompletionQueued − loadCompletionDelivered − loadCompletionCancelled` | `loadCompletionLive` |
| `lsq0`，普通写组 | `storeBufferSent − storeBufferCompleted` | `storeBufferInFlight` |
| `lsq0`，普通逻辑写 | `storeBufferLogicalSent − storeBufferLogicalCompleted` | `storeBufferLogicalInFlight` |

合并两笔写后下发一组，发送流量分别为一组、两笔。若发布应答落在 END 之后，两份在途余额都要保留。收支相等只能说明模型内部计数一致。

## 非临时写的资源与发布

沿[核内写组](../doc/store.md#已提交的非临时写)看开组、封行、下发和回核，再沿[共享端发布](../doc/coherence.md#流式写的发布)看权限与内存确认。核心拍与 Ruby 拍分别结算。

`ntOpened`、六项 `ntSeal*` 的总和、`ntLineGroups` 和 `ntCompleted` 依次表示开组、封行、成功接纳和回核。相邻累计量之差对应开放、就绪含重试、在途三种存量。核对跨窗结果时保留两端的存量差。核内按核心拍累计各阶段驻留与占用。转入、发送、提交可在同拍受阻，三处计数不能直接相加。`ntFenceWaitCycles` 计排空等待，`ntFenceTailCycles` 只计发布应答已齐后的额外等待。

`ntWcSlotCycles` 和 `ntInFlightCycles` 在数量改变前和读取端点时按核心拍结算旧值，跨越停拍仍按实际间隔累计。部分行接纳后两种资源同时占用，不能相加当作总时间。起止的 `ntWcSlotsLive`、`ntInFlightLive` 记录跨窗存量。`ntResponseCycles` 按回核结算整笔时长。两端都没有在途项时，它应与窗口内的 `ntInFlightCycles` 相等。

接纳时按初态分别计 `ntAbsent`、`ntShared`、`ntHome`、`ntLocalRecall` 和 `ntRemoteRecall`。`ntInvTargets` 按排除写者后的实际目标计数。`ntFull`、`ntPartial` 在发布点统计，`ntReadMerge` 在发布时计部分行向内存补读，`ntOwnerMerge` 在接纳时计需要独占者提供底值的部分行。其余部分行使用 home 的有效备份。跨窗相减前需核对未发布的请求。`ntWritebackBlocked` 计流式写后继因前组尚未收到内存确认而被挂起的次数。`ntPublishCycles` 和 `ntWritebackCycles` 分别累计接纳至发布、发布至内存确认的 Ruby 周期。`ntWritebacks` 按确认记账，可能跨过窗口边界。

## 需求读与返回

- `L1D_PEND_MISS.PENDING` 在每个核心拍积分仍占填充信用的需求读。页表读取也计。预取信用由首次需求接入开始计数，私有 L2 读传回时结束。相同行的等待者数量与占用信用数分开。
- `FB_FULL` 是曾被 L1 填充容量拒绝的需求仍等不到容量的周期并集，`FB_FULL_PERIODS` 是这段等待的上升沿。私有读进入返回段时总信用可用，分组的读名额要等数据到达才可用。开启 `l1_fill_tracking_entries` 后，总记录已满也可以让需求继续等。此时 `fillOccupancy` 仍只计信用。
- `Dcache.dataFillReadyEntryCycles` 对已就绪且未释放的记录数积分。`dataFillInstallBlocked` 统计申请安装带宽被拒的次数。`dataFillInstallServiceCycles` 则累计授予拍至末拍之前的实际传输周期，按窗口截断，撤销时停止。整行一拍装入贡献 0。它不依赖控制器在这段时间检查了几次。
- [MESIF 的接纳检查](../../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm)把因 L2 无空闲填充项、核外读窗口满或私有读无法预约而被拒的需求与软件预取按控制器拍去重，作为 `L2_STALLS` 代理。`l2DemandFillBlockedCycles` 只计实际检查填充项且失败的周期。先被核外读窗口拒绝的请求尚未检查填充项，不会增加这个子集。未重试的拍和已经获准的排队等待不计入该代理。重试次数和预约延迟之和都可能超过窗口周期，不能直接代替它。L1 与 L2 可有不同请求同拍受阻，两个事件不相加。
- `Dcache.privateReadIssueWaitCycles` 记录 L1 在选牺牲行前因单边读通道超前而等待的拍数，含写回填及预取，按拍去重。此时尚未请求 L2 预约或占有新填充项。它与已到达 L2 的其他请求可能时间重叠。该归因是模型假设，不能用两类计数的差额代替硬件事件。
- 在 MESIF 的单线程 Marker 窗中，私有 Dcache 的 `DemandReadFill` 探针只通知有无需求读填充的变化。CPU 先结算旧区间，再更新新值。处于运行态时，`CYCLE_ACTIVITY.CYCLES_L1D_MISS` 统计这些忙周期，`STALLS_L1D_MISS` 统计其中没有执行动作的周期。检查前者与 `PENDING_CYCLES` 的关系时须排除停机区间。无该探针时沿用请求包范围。`modelPacketL1MissCycles` 始终保留从确认 L1 未命中到请求包返回的旧范围。
- 在 MESIF 中区分 LLC 标记查找未命中、[home 开始等待内存](../../../src/mem/ruby/structures/CacheMemory.cc)和请求核获知缺失。仅由对端供数的读不会进入后两层。探查失败转向内存或合入内存请求时，分别以转向或合入的时刻为 home 边界。前两种起点对应的无执行动作周期并集见 `modelLlcLookupStalls` 和 `modelHomeReadStalls`。
- 协议没有单发缺失通知包。记私有 L2 发出时刻为 S，home 登记内存等待的时刻为 H。估计请求核获知时刻为 `H + max(0, H − S) + Q`。第二项用去程近似回程。Q 为本次实际发往内存目录前的额外查询时间，初始需求读缺失用 18 个核外拍折算到 tick，转向和合并取零。镜像回程只影响计数，查询本身计入访存时序。没有私有 L2 发出时刻的包只进入 home 层，计入 `modelMissingL2Send`。如果数据先返回，之后不再出现该包的通知。
- `CYCLE_ACTIVITY.STALLS_L3_MISS` 从估计通知到达算到需求读包交付，统计至少一笔在途且没有执行动作的周期。跨过通知时刻的跳拍区间只取后半段。同核多笔重叠只计一次。`modelHomeReadCycles`、`modelKnownReadCycles` 分别是两个起点下未加执行条件的周期并集。`outstandingL3Misses` 是端点已可见的包数。`OFFCORE_REQUESTS_OUTSTANDING.L3_MISS_DEMAND_DATA_RD` 使用相同通知假设，按核外事务逐笔积分，到私有 L2 回包为止，合并方式和终点均不同。
- `CYCLES_MEM_ANY` 用需求负载在途的并集。按优先级分成等待已接纳包、无在途包但有翻译、其他 LSQ 负载阶段，分别见 `admittedLoadCycles`、`translationWithoutPacket`、`localLoadCycles`。这些阶段可被其他负载覆盖。三个诊断量相加等于并集，不能据此反推每笔访问的延迟。

## TMA 槽位

当前 [TmaStats](../../../src/cpu/o3/tma_stats.cc) 限单线程、分配宽度 6。需要生命周期与空槽分项时，完整窗口可按以下关系读 `{core}tma.` 组。

```text
slots = retiring + badSpeculation + frontendBound + backendBound
      + pending + otherSquashes + unknownSquashes + unattributed
```

- 只追踪窗内分配。组尾退休归 `retiring`，已确认错误投机的撤销归 `badSpeculation`，其余按已知其他原因或未知原因分列。END 仍在途的槽归 `pending`。窗前分配、窗内退休单列 `carryInRetired`，不加入等式。
- 空槽按合格投机恢复、单独前端不足或单独后端受阻归类，合格恢复空槽已包含在 `badSpeculation`。前后端条件重叠时用 `overlapEmpty` 诊断，在 `unattributed` 只计一次。`frontendBackendOverlap` 和 `overlapEmpty` 来自同一计数器。分支撤销、恢复空槽等子项也不能再加到总数。
- 跳拍按实际经过的周期补计占用、等待、无发射和无启动周期。只有已知持续的条件才用于归因，其余留在未归因。
