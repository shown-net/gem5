# SPR 结构参数与派生值

[配置入口](README.md) · [microarchitecture.yaml](../../../configs/spr/microarchitecture.yaml) · [执行服务与指令](instructions.md) · [组件时序](../doc/README.md)

按 YAML 路径查表。核内字段共用 `o3.` 前缀，其他小节给出根键。同一行并列的短名沿用前一字段的父路径，数值与字段顺序对应。容量用项、槽或字节，带宽用每拍可接纳的数量。拍数是相应时钟域的周期数，除带符号的偏移和转发修正外，容量和延迟均按非负量读取。是否允许零以及它关闭哪一项取决于消费者。

例如要找 BTB 第二级的组索引，依次取 `o3.branchPred.btb.levels.1.indexingPolicy.set_shift`，默认右移 5 位。查第二个 ALU 的发射间隔则取 `o3.executionPorts.intALUs.1.issueInterval`。两处的 `1` 都是向量下标。列表型叶子如 `historyLengths` 整体取值。

| 查找范围 | YAML 根键 | 对应机制 |
|---|---|---|
| [宽度和连接](#宽度和阶段连接) · [前端和预测](#前端与预测) | `o3.bac`、`fetch`、`frontend`、`branchPred` 和阶段部件 | [同拍顺序](../doc/timing.md) · [分支预测](../doc/branch.md) · [字节与来源](../doc/frontend.md) |
| [分配与存储](#分配prf-与派生存储) · [执行](#执行端口服务和动作) | `o3.rename`、`stackEngine`、`rob`、`sharedIQ`、`iew`、`executionPorts`、`executionFUPool`、`resultForwarding` | [资源归还](../doc/rename.md) · [调度与发射](../doc/scheduler.md) · [执行与发布](../doc/execution.md) |
| [访存与顺序](#访存写发布与顺序服务) | `o3.lsq`、`o3.commit` | [读与重试](../doc/load.md) · [写入发布](../doc/store.md) · [恢复与退休](../doc/commit.md) |
| [翻译](#mmu) · [缓存](#cache) | `mmu`、`cache` | [遍历](../doc/translation.md) · [私有缓存](../doc/cache.md) · [MESIF](../doc/coherence.md) |
| [系统、内存和网络](#系统内存和网络) | `system`、`kvm`、`isa`、`memory`、`network` | [互连](../doc/interconnect.md) · [内存控制器与 DRAM](../doc/dram.md) |

## 核内参数

本节时间均为核心拍。正向连接允许尚未执行的接收者同拍消费，反馈最早在下一拍观察。可调延迟归接收者，固定时序由[核心边沿和 StageLink](../doc/timing.md)规定。

dev 构造时要求 FTQ、ROB、共享 IQ、LQ 和 SQ 总容量，以及派发、发射和读写端口的每拍预算为正。共享 IQ 的向量、读和写数据分类限额可以单独设为零，表示取消对应分类的额外限制。

### 宽度和阶段连接

| `o3` 下的字段 | 正式值 | 消费者 |
|---|---|---|
| `rename.width`、`iew.dispatchWidth`、`iew.issueWidth`、`commit.width` | 每拍 6、6、12、8 | 分配、派发、发射和退休分别仲裁。受 [MaxWidth](../../../src/cpu/o3/limits.hh) 的 32 槽上限约束，有序操作还要求分配和退休各至少 5 槽 |
| `rob.numEntries`、`rob.fromRename`、`iew.fromRename` | 512 槽、1 拍、2 拍 | Rename 预留，ROB 收到成员时沿用预留。组内预留与驻留都归零才还槽 |
| `bac.fromFetch`、`fetch.fromRename`、`rename.fromIEW`、`iew.fromCommit` | 各 1 拍 | 目标反馈、接收背压、执行信用和退休反馈。Commit 到 Fetch、BAC、Rename 固定次拍 |
| `iew.dispatchToSelect` | 6 拍 | 从[实际派发](../../../src/cpu/o3/iew.cc)起算。候选达到最短驻留时间后仍须通过依赖与端口仲裁。重试沿用原派发拍 |
| `iew.writebackAfterSelection` | `false` | IEW 默认先写回再选择。设为 `true` 时先关闭本拍选择，再写回，最后复查已获授的读。该开关作用于整轮 IEW 写回，固定旁路仍按各自期限推进 |
| `commit.fromIEW`、`iew.issueToExecuteDelay` | 2 拍、1 拍 | 完成和纠正消息按前者到达 Commit，分支方向与目标仍在 1 拍后单独送达。后者约束普通发射路径，显式动作按读点执行 |
| `commit.trapLatency` | 13 拍 | 常规异常到期后仍须仲裁 |

SPR 组件前端跳过通用 Decode，IDQ 与 Rename 同拍握手。阶段通信由接收者持有的连接延迟决定。

### 前端与预测

[取字和来源](../../../src/cpu/o3/frontend.cc)的预算、[BAC](../../../src/cpu/o3/bac.cc) 的搜索范围与 [BTB](../../../src/cpu/pred/multi_level_btb.cc) 的索引独立。下表前三行归 `o3.bac`，取字到 IDQ 归 `o3.frontend`，预测策略和 BTB 归 `o3.branchPred`。

| 字段 | 单位、默认值与约束 | 归属与消费者 |
|---|---|---|
| `fetchTargetWidth`、`minInstSize`、`numFTQEntries`、`maxFTPerCycle` | 独立搜索 64 B、步长 1 B、FTQ 8 项、每拍最多 4 个目标，四项均须为正 | BAC 生成目标，Fetch 消费 FTQ。组件路径要求单线程，x86 固定开启 `decoupledFrontEnd`。目标数不等于每拍取跳数 |
| `targetRevisitBytes`、`targetRevisitCycles` | 64 B、2 拍，区域为二次幂，两项同时为 0 可关闭 | BAC 同区目标重访，条件目标间隔最多 1 拍 |
| `untrackedRedirectCycles` | 9 拍，0 关闭附加等待 | BAC 对无供给历史的译码纠正重新查询目标。预译码发现返回时先检查迟到的 BTB 副本能否赶上反馈 |
| `instructionBytes.bufferBytes`、`bytesPerCycle` | 请求和驻留块 64 B，每拍 32 B。块须适配缓存行，服务宽度为正的二次幂且整除块 | 请求和驻留共用一个块大小，`fetchBufferSize` 仅供通用路径使用。回包次拍可用 |
| `instructionBytes.residentBlocks`、`requestDepth` | 16 块、8 笔。请求深度为正，驻留块至少为深度加一 | 需求和前瞻合计受限。同线程未完成取指翻译时暂停新前瞻 |
| `mite`、`dsb`、`ms` 各自的 `instructionsPerBatch`、`opsPerCycle`、`batchOps`、`latency` | 按三种来源顺序，每批接纳上限为 6、64、1 条指令，交付为 6、8、4 单位/拍，缓冲片段均最多 64 单位，延迟均 1 拍。前三项须为正 | 各来源独立准备，按最老来源供给。`mite.lcpCycles` 为每条长度改变前缀另等 3 拍 |
| `dsb.numSets`、`associativity`、`opsPerEntry`、`maxRegionOps` | 64 组、8 路、每项 8 编码槽、每 64 B 区域 28 槽。组数为正的二次幂，路数和项容量为正，区域上限 0 表示关闭 | DSB 逐项填入，取跳封口，次拍可见。超出区域容量时保留一项拒绝记录直到替换或失效 |
| `miteRedirectCycles` | 13 拍，0 关闭 | 需要恢复映射的重定向给新 MITE 批次设最早就绪时间，与取字和映射恢复重叠 |
| `dsb.itlbRefillRuns` | 32 个连续解码段，0 时允许立即重新安装 | iTLB 容量替换后，已接受模板候选的取跳或 64 B 结束边界计一段。候选来自旧代次时丢弃，不推进计数 |
| `idq.capacity` | 144 项，须为正 | IDQ 排队与已发未确认共享容量，不能只数等待队列 |
| `requiresBTBHit`、`updateBTBAtSquash`、`ras.numEntries` | true、true、16 个返回地址 | [BPredUnit](../../../src/cpu/pred/bpred_unit.cc) 对非预译码路径要求 BTB 命中，取跳纠正在截断时更新 BTB。关闭第二项后推迟到提交。近返回目标由 RAS 提供 |
| `indirectBranchPred.protectReferences` | 64 次表项引用，0 关闭保护 | 间接目标组已满且最旧项仍在保护范围内时尝试更长历史。命中和训练都可刷新表项的最后访问序号 |
| `conditionalBranchPred.defaultLatency`、`historyLengths` | 0 拍，历史 22、58、388 位。三项为正、递增且末项为 388 | [GoldenCoveBP](../../../src/cpu/pred/golden_cove.cc) 只在取跳时更新路径，只有提供预测的基础表项或仍匹配的带标签项接受训练 |
| `btb.levels` 按 0、1、2 排列，各层的 `numEntries`、`associativity`、`latency`、`inclusive`、`replacement_policy` | 三级各 128/6144/12288 项、4/6/12 路、0/1/2 拍，均包含，依次采用 LRU、LIP、LIP。组数为二次幂，首级须包含 | `replacement_policy` 的 `lru`、`lip` 由[策略构造器](../../../src/python/gem5/components/cachehierarchies/ruby/abstract_ruby_cache_hierarchy.py)转为每级的 `replPolicy` 对象 |
| 各层 `indexingPolicy.set_shift`、`tag_bits`、`full_address_tag` | 各右移 5 位，标签 64 位，使用完整地址 | [索引策略](../../../src/cpu/pred/btb_entry.hh) 生效时，层上的 `tagBits`、`instShiftAmt` 不再作为独立覆盖项 |

[SPR dev 板级构造](README.md#板级装配)固定开启 `branchPred.installRasSites` 返回站点学习。RAS 正确预测且提交时仍缺失站点的返回会登记到 BTB，近返回目标始终由 RAS 提供。通用预测器默认关闭站点学习。

### 分配、PRF 与派生存储

下表前五行归 `o3.rename`，栈引擎和共享调度器直接挂在 `o3` 下。

| 字段 | 单位与约束 | 归属与消费者 |
|---|---|---|
| `branchCheckpoints` | 48 个未决分支，0 关闭限额 | Rename 预留，解析或恢复时释放 |
| `mapRestoreCycles` | 5 拍，0 关闭等待映射的条件 | 从 Rename 收到合格的投机截断开始。与 IEW 的撤销确认并行，映射可见且确认已到后，正确路径可竞争资源 |
| `numPhysIntRegEntries`、`numPhysFloatRegEntries`、`numPhysFloatWideEntries` | 整数 268、浮点 320、其中宽向量 220 项 | PRF 分配与空闲表负责信用。需要宽向量信用的指令须有可用宽项，宽项总数不超过共享浮点项数 |
| `renameImmediateLimit`、`renameOffsetMergeLimit`、`simpleLeaMinOffsetBytes`、`simpleLeaMaxOffsetBytes` | 立即数范围 `[−1024,1024)`、叠加偏移 `[−256,256)`、总位移 `[−4096,4095]` B | [Rename](../../../src/cpu/o3/rename.cc) 要求位移上下界包含零，还须检查后继、标志用途和指令形式 |
| `projectImmediateFlags` | 默认开启，以 `rename.width` 为观察上限 | [立即数更新](../doc/rename.md#独立的标志结果)可以先发布通用寄存器值，仍有用途的标志另等端口。控制流和未知读写中断观察。关闭后恢复对紧随后继和块首的判断 |
| `stackEngine.minOffsetBytes`、`maxOffsetBytes`、`minImmediate`、`maxImmediate` | 位移 `[−4096,4096]` B 跨过零，立即数 `[−1024,1023]`，上下限有序 | `o3.stackEngine` 跟踪栈偏移，超界时按原路径同步 |
| `sharedIQ.numEntries`、`vectorEntries`、`mathEntries`、`loadEntries`、`storeAddressEntries`、`storeDataEntries` | 248 槽，总量内向量、算术、读、写地址、写数据分别限 108、96、69、48、41 槽，类别可重叠 | 共享调度器同时检查总量与类别，撤销和重发按持有者结算 |

[X86O3CPU](../../../src/arch/x86/X86CPU.py) 在 `unproxyParams` 解析完最终覆盖后，用 ROB 槽数 R、整数信用 I、浮点信用 F 派生功能寄存器数，再供 [CPU](../../../src/cpu/o3/cpu.cc) 创建寄存器文件和记分牌。功能存储容纳内部中间值，不能反向增加 Rename 信用。

```text
numPhysIntRegs   = I + R × 16 × 4
numPhysFloatRegs = F × 8 + R × 16 × 2
numPhysCCRegs    = (I + R × 16) × 5
```

默认三项分别为 33,056、18,944 和 42,400。覆盖容量后按上述公式重算。未连接组件前端的通用 x86 O3 保留类默认存储数及显式存储覆盖。

### 执行端口、服务和动作

`o3.executionPorts` 持有每核共享的端口实例，`o3.executionFUPool` 绑定服务。当前 [X86O3CPU](../../../src/arch/x86/X86CPU.py) 创建端口、整数资源和 FU 池，[执行资源](../../../src/cpu/o3/fu_pool.cc)负责实际授予。

指令的可用端口和计算延迟见[服务与动作](instructions.md)。此处规定端口实例、路径和共享资源的约束。`intALUs` 下标 0、1、2、3、4 依次对应 p0、p1、p5、p6、p11。每个实例及 `intSHFT`、`intSlow`、`intBM`、`intBranch` 各自都有下表的三个时间字段。

| 字段 | 单位、约束与消费者 |
|---|---|
| `o3.executionPorts.balancePending` | 默认关闭。开启后[预留 IQ](../doc/scheduler.md#从派发到选中)时给合格的非访存动作选定单个端口，释放时归还在途计数。常规轮转仍负责未绑定的动作 |
| `o3.executionPorts.intALUs`、`intSHFT`、`intSlow`、`intBM`、`intBranch` | 整数执行资源的 `issueInterval` 至少 1 拍，`completionDelay` 与 `prfDelay` 为结果形成后到完成和写 PRF 的附加拍数，默认三项依次为 1、0、0 拍 |
| `o3.executionPorts.intDivider.quotientLatency32`、`quotientLatency64`、`remainderLatency32`、`remainderLatency64` | [整数除法器](../../../src/cpu/o3/int_execution.cc) 按字段顺序取 `[12,11,10]`、`[14,14,14]`、`[15,15,14]`、`[18,18,18]` 拍。每行须有三项，依次对应被除数低半、高半和除数 |
| `o3.executionFUPool.fpDiv64ActiveCycles`、`fpDiv32ActiveCycles`、`fpDiv64PowerOfTwoLatency`、`fpDiv64PowerOfTwoActiveCycles` | 普通 64/32 位浮点除法活动 8/5 拍，符合二次幂特例的 64 位除法延迟 13 拍、活动 7 拍。特例延迟设为 0 即关闭该特例 |
| `o3.executionFUPool.fpDiv64AssistLatency`、`fpDiv64AssistInterval`、`fpDiv64AssistActiveCycles` | 同一 FU 池内 assist 路径的延迟、接纳间隔、活动时间，分别为 142、134、42 拍。延迟为 0 即关闭该特例。活动拍用于统计，特例未给正活动拍时沿用普通路径，普通活动拍为 0 时按结果延迟记录 |
| `o3.resultForwarding.paths` | [结果路径](../../../src/cpu/o3/IntExecution.py) 以 `producerFamily`、`producerPort`、`resultKind`、`consumerFamily`、`consumerPort`、`sourceIndex` 匹配。端口和源序号用 −1 表示任意。`delay` 是相对标称结果的有符号拍数，同一输入和端口不能重复命中，也不能早于真实产值 |

[整数授予](../../../src/cpu/o3/fu_pool.cc)同时看服务的间隔和对应整数资源的 `issueInterval`。例如 64 位 IMUL 要通过 `integer_slow` 和 `intSlow`。时间戳读取的内部算术也在实际选中的 ALU 上消耗一次间隔，不生成额外的寄存器结果。显式 XED 动作走 `matchAction`，按[动作域](instructions.md#服务与间隔)的间隔消耗通道。给五个 `intALUs` 改间隔不会替代对显式 ADD 动作的设置。

默认 `resultForwarding.paths` 为空，按原生转发规则选路。非空时每项先建成 `ResultPathRule`，再写入路径列表。除法器的活动、占用、结果发布和依赖唤醒见[执行部件](../doc/execution.md)。

### 访存、写发布与顺序服务

下表末行的顺序服务归 `o3.commit`，其余字段归 `o3.lsq`。具体入口见 [LSQ](../../../src/cpu/o3/lsq.cc) 和 [LSQUnit](../../../src/cpu/o3/lsq_unit.cc)。

| 字段 | 单位、默认值与生效条件 |
|---|---|
| `LQEntries`、`SQEntries`、`cacheLoadPorts`、`cacheStorePorts` | 192 个读项、112 个写项，每拍读写端口预算 3、2。已提交写组另占行容量 |
| `loadCompletionWidth`、`loadWakeupPredictionCycles`、`addressWaitReadCredits` | 共享完成每拍 3 笔。直接消费者提前选择起点为读接纳后 4 拍。旧写地址未知时与锁后独立取行共用 8 笔在途额度，三个字段均须为正，组件前端的预测唤醒还要求连接 `resultForwarding` |
| `loadWakeupSelections` | 每笔合格读默认提供连续 2 拍的提示。1 只给第一拍，0 关闭读提示。固定期限结果仍在发布时唤醒。提示次数不限制实际唤醒后的重试 |
| `splitLoadResources`、`splitLoadAssemblyWidth`、`splitLoadExtraLatency` | 跨行读组装 6 份资源，每拍准入 1 笔，额外 7 拍。启用资源、组装宽度或额外延迟时需要正的读完成宽度 |
| `storeForwardingLatency`、`storeAddressForwardLatency` | 单写完整覆盖基础 4 拍。适用时还受写地址有效后 11 拍限制，取较晚时间 |
| `storeCompletionCycles` | 普通可缓存写从执行到通知完成至少 2 拍，0 取消这项限制。已知的地址仍可用于消歧。跨行拆分、NT、带锁和特殊访问不走这条路径 |
| `halfWidthPartialMergeLatency`、`blockedLoadReturnExtraLatency` | 低半覆盖等缓存回复后合并 14 拍。精确双写在数据齐备后并行取数一次，用同一基础服务加合并，共 4＋14 拍。合并与受阻返回额外 2 拍互斥。正延迟要求共享读完成服务 |
| `committedStoreLineCapacity`、`storePrepareLookahead` | 普通已提交写 16 行，0 表示留在 SQ。独立行缓冲不能同时使用 CPU checker。提前申请权限从 SQ 队首看 24 项，0 表示全队列。扫描深度是模型参数。取权不发布写数据 |
| `storePreparePoint` | [普通写](../doc/store.md)默认 `Address`，地址有效后可申请。设为 `Operands` 还要等写数据，`Retirement` 要等退休许可，在移入写组之前尝试，`Write` 只由真正的写请求取得权限。没有组件前端或开启 checker 时不允许推测申请。带锁读与 NT 合并规则另行处理 |
| `splitStorePageLatency` | SPR 默认 19。符合条件的跨 4 KiB 用户态普通写在直接发布前额外等待的核心周期数。与同页拆分写的行组移交独立 |
| `retainStoreEntries` | 默认关闭 | 开启时，已交给行缓冲的普通写在确认前仍占用写队列的逻辑项。用于区分行容量和每条写指令的占用 |
| `ntCombineSlots`、`ntOutstandingLimit`、`ntMaxResidence` | WC 16 槽，按 PA[6] 均分，须为正偶数。在途上限 16 组，驻留上限自开组起 65,536 拍，均须为正 |
| `ntFullFenceLatency` | 整行 NT 接纳到架构 SFENCE 或 MFENCE 自身服务之间至少 500 拍，与发布等待重叠，0 关闭 |
| `lockedPrepareBarrierLimit` | IQ 与 MemDepUnit 在至多 15 个未完成锁定内部读屏障下允许提前准备，0 关闭提前准备。显式屏障仍生效 |
| `lockedReadBarrierLimit` | SPR 默认 24。正值允许普通读在至多该数量的锁指令内部屏障下先翻译并尝试独立取行，与等待写地址的读共享 `addressWaitReadCredits`。[满足条件的读](../doc/load.md)可提前取值并监听写入，其余等放行后重新取值，显式屏障仍生效 |
| `lockedStoreBarrierLimit` | SPR 默认 24。正值允许普通拆分写在至多该数量的锁指令内部屏障下计算和翻译地址，仍由 SQ 保存结果并按序授权发布 |
| `pauseServiceCycles`、`orderedTimestampServiceCycles`、`lfenceServiceCycles`、`fullFenceServiceCycles` | 核心 PAUSE 为 33 拍。Commit 的 RDTSCP、LFENCE、MFENCE 分别为 25、6、18 拍。0 取消相应的附加时限。顺序资格、旧写排空和端口需求另算，RDTSCP 在组件前端仍须取得整数服务 |

普通 RDTSC 的采样间隔和读延迟固定在 [IQ](../../../src/cpu/o3/inst_queue.cc)，`orderedTimestampServiceCycles` 只控制 RDTSCP。两者的[发射与顺序](../doc/commit.md#有序指令的来源和执行)不同。

[同行普通读和双写合并](../doc/load.md#同行读写和双写合并) 的资格由时序模型决定。稳定 L1 非重叠读仍消耗真实读口和返回带宽。仅当双写足以完整供数时才省去该读的数据请求。

## 地址翻译与缓存

### `mmu`

[MMU 构造](README.md#板级装配)给 ITB 和 DTB 各自的一级表，共享 STLB 和前缀缓存。下表未指定方向的 `next_level_hit_latency`、`next_level_miss_latency` 和 `walker` 字段分别属于 `itb` 与 `dtb`。下列延迟以核心拍计，PTE 实际访存耗时另算。

| 字段 | 单位、默认值与约束 | 消费者 |
|---|---|---|
| `itb.size`、`itb.itlb_4k_ways`、`dtb.size`、`dtb.dtlb_4k_ways`、`stlb.size` | ITB 256 项 8 路。SPR 数据成对替换要求 96 项 6 路。共享二级表要求 2,048 项。一级项数须为正并能被相应路数整除，同一表不能同时指定指令和数据 4 KiB 路数 | [TLB](../../../src/arch/x86/tlb.cc) 的页型与访问方向决定替换域 |
| `itb.itlb_4k_reuse_cycles` | 24 拍，0 只取消额外等待 | 256 项 8 路 ITLB 查到本组所有路受保护，且在 STLB 命中 4 KiB 页时增加。要求有正延迟 STLB |
| `next_level_hit_latency`、`next_level_miss_latency`、`dtb.store_4k_extra_cycles` | 取指命中/缺失 17/7 拍，数据 9/0 拍，数据侧 4 KiB 写命中再加 2 拍 | STLB 响应和写查询接收，数据侧成对替换与写服务要求已连接 STLB 且命中延迟为正。0 拍缺失不免除后续遍历 |
| `dtb.store_4k_forward_cycles` | 4 拍，0 关闭提前返回，必须小于写命中总延迟 | 空闲查询口的首条需求写可提前取得 4 KiB STLB 命中的结果。后来的请求仍按完整命中时间复用一级表项 |
| `dtb.adjacent_reads` | 同一页内至少 8 次合格读取。0 关闭，启用时至少 2 次 | [相邻页探测](../doc/translation.md)要求相邻行方向及指定边界，使用实际 Walker 槽位和 PTE 读取 |
| `dtb.stlb_read_probes`、`dtb.load_walk_tail` | 一个线程同页同返回拍最多 2 次独立读探测，0 不合并。新发的读在前 8 拍可看到同页遍历刚填入的叶项，0 关闭 | 共享命中仍按原发起拍加命中延迟交付。已到期和异方向的跟随读沿用遍历回复 |
| `walker.max_active_walks`、`prefix_hit_latency` | 取指 1 槽、前缀命中 1 拍，数据 4 槽、11 拍 | [Walker](../../../src/arch/x86/pagetable_walker.cc) 给领头请求分配，跟随请求共享服务并独立判权 |
| `dtb.walker.pte_response_latency`、`root_response_latency`、`slot_reuse_latency` | 每笔 PTE 回复处理 2 拍，根响应附加 11 拍，退出服务后再隔 8 拍可重用 | 遍历状态与槽位分开，复用间隔不计入实际服务占用 |
| `itb.walker.pte_response_latency`、`dtb.walker.accessed_assist_cycles` | 取指 PTE 回复处理 12 拍。数据叶项 A 或 D 首次更新的辅助服务 640 拍 | [Walker](../doc/translation.md) 对数据侧辅助串行服务，实际页表访问、条件写与重放另计。0 关闭附加等待 |

### `cache`

[三级 MESIF 构造](../../../src/python/gem5/components/cachehierarchies/ruby/mesif_three_level_cache_hierarchy.py)把私有控制器接在核心时钟域，home 接在 uncore 时钟域。这里的拍按实际接收控制器计。

[阵列初始化](../../../src/mem/ruby/structures/CacheMemory.cc)要求容量能被路数和行大小的乘积整除，组数大于 1。当前 L1I、L1D 都开启页内预查，要求 64 组、64 B 行、从位 6 开始选组、索引除数 1。L1D 的 [LRU3PLRU4](../../../src/mem/cache/replacement_policies/lru3_plru4_rp.cc) 还要求恰好 12 路。改变几何时要同时满足这些条件。

`private_read_*` 和 L1 填充参数交给私有控制器的 `Dcache`。L2 填充容量交给它的 `L2cache`。传回与锁操作定时在私有协议机上，两个响应宽度交给 Sequencer。共享数据和 SF 则在 home 的 `L2cache`，两处同名阵列分属不同对象。

| 字段 | 单位、默认值与约束 | 消费者 |
|---|---|---|
| `geometry.l1i_size`、`l1i_assoc`、`l1d_size`、`l1d_assoc`、`l2_size`、`l2_assoc` | L1I 32 KiB 8 路、L1D 48 KiB 12 路、私有 L2 2 MiB 16 路。组数等于容量除以行大小与路数的乘积 | 私有阵列。[L2 选组](../doc/cache.md)保留 2,048 组和完整物理行身份 |
| `l1i_data_access_cycles` | 3 拍 | L1I 页内预查和需要的物理重查各自的阵列下界。预查与翻译重叠，同一拍可启动一次 |
| `l3_miss_notice_extra_ps` | `0` | 在发起核获知需求读 L3 缺失的估计往返时间上增加的皮秒数。仅用于观测，不延迟数据、协议或 CPU 唤醒 |
| `track_offcore_lines` | `false` | 开启[私有 L2 外发历史](../doc/coherence.md#怎样核对访问来源)，在 Ruby 实例内按物理行保留是否见过数据响应。额外主机内存与不同物理行数成正比 |
| `l1_refill_bytes_per_cycle`、`l1_dirty_writeback_cycles`、`private_read_bank_interval`、`l1d_data_access_cycles` | 每拍安装 64 B，带宽须为正，脏写回 3 拍，同组私有读接纳间隔 2 拍，L1D 数据访问 3 拍 | 私有阵列安装、替换与读服务 |
| `forward_ready_fill` | `true` | 允许在数据和权限就绪之后、安装之前新到的操作数读直接加入。关闭后该读等安装唤醒再查。已经登记的读照常返回 |
| `ordered_fill_install` | `false` | 开启时按就绪顺序保留一条待安装的行，下一次检查在端口可能开放或该行到达末拍。默认各行逐拍重试。会影响其他协议转移可用的预算 |
| `l1_fill_response_width`、`l1_request_return_width`、`sequencer_max_outstanding_requests` | 每拍最多 3 项填充返回，请求与返回共用 3 项预算，在途最多 128 笔 | Sequencer 接纳和返回，两种宽度不能相加 |
| `queued_fill_before_cpu` | `-1` | 仅针对积压。`-1` 表示尽量在 CPU 前交付，`0` 全部后置，正数为 CPU 前可交付的包数上限。余包在 CPU 后使用本拍余量。直接供数、安装和包传输延迟沿用原规则 |
| `l1_fill_capacity`、`l1_read_fill_bank_capacity`、`l2_fill_capacity` | L1 共 16 项，每个读填充 bank 上限 8 项，L2 共 48 项。各自设为 0 时取消相应信用上限 | 私有 L2 读进入传回段时释放总信用，数据到达时释放 bank 名额。合并访问不新增独立填充 |
| `l1_fill_tracking_entries` | 0，关闭独立的条目上限 | L1 填充和升级的总记录数，含已归还信用的在途读和等待安装的行。安装、撤销或结束后才释放记录。与整个私有控制器共用的 `l1_tbe_capacity` 分别检查 |
| `l2_data_response_cycles`、`l2_demand_miss_cycles`、`locked_refill_extra_cycles`、`locked_upgrade_restart`、`locked_acquire_restart` | L2 数据响应 11 拍，需求缺失 8 拍，带锁准备回填附加 12 拍，升级与取数重查分别延迟 22、32 拍 | 私有控制器，重查还要确认权限 |
| `l2_return_cycles`、`private_read_queue_cycles`、`private_read_burst` | 11 拍响应内最后 4 拍为私有读传回，须满足 `0 ≤ l2_return_cycles < l2_data_response_cycles`，0 拍表示取消独立传回段。bank 最多提前预约 4 拍，连续 3 条私有数据读后共享路径周转 1 拍 | bank 等待另计。空闲时两个 bank 可一起启动，传回路径允许一行等待。burst 为 0 时仅限各 bank 的启动间隔 |
| `private_read_overlap_slots` | 上限 6 项，0 表示关闭交错重叠 | 同一 PA[6] 分组内，按 PA[7] 区分两半。用另一半仍占名额的读抵扣部分周转时间，只有未开始传回的读可抵扣启动间隔。每行仍占实际传输拍，空闲后清除未用额度 |
| `peer_read_data_extra_cycles`、`dirty_peer_data_extra_cycles`、`dirty_l1_read_response_interval`、`clean_owner_read_ack_extra_cycles` | 对端读额外 143 拍，脏数据附加 9 拍，脏 L1 响应间隔 24 拍，干净持有者读确认额外 80 拍 | 对端读附加量按固定核对的串行请求端到端校准，包含当前网格和 home 转发的剩余误差。只对 GETS 供数生效，纯确认与取权另计 |
| `peer_ownership_extra_cycles`、`memory_ownership_extra_cycles`、`clean_ownership_response_interval`、`dirty_ownership_response_interval`、`memory_ownership_response_interval`、`ownership_response_burst` | 对端和内存取权附加 137、108 拍，干净、脏、内存响应间隔 20、28、34 拍，突发额度 10 项，启用这项调度时须为正 | 私有取权响应，延迟与带宽分别约束 |
| `peer_read_data_extra_ps`、`peer_ownership_extra_ps`、`memory_ownership_extra_ps` | 默认各为 0，非负整数皮秒 | [装配](../../../src/python/gem5/components/spr.py)按配置核频率换算后四舍六入五取偶到整拍，加在对应 `_extra_cycles` 上。只改变私有控制器中的额外延迟，不改变响应间隔 |
| `clean_ownership_response_interval_ps`、`dirty_ownership_response_interval_ps`、`memory_ownership_response_interval_ps` | 默认各为 0，非负整数皮秒 | 同样按核频率换算到整拍，加在各自的取权响应间隔上。首次附加延迟和突发额度独立设置 |
| `resident_ownership_response_interval` | 默认 0，关闭。正值按每行间隔限制由 home 驻留数据完成的取权 | 数据与最后一次确认齐备后才预约。与内存响应共用请求侧突发额度，驻留数据只付一次交付拍和排队，不加内存周转。直接对端供数及无数据升级不走该路径 |
| `l3_assoc`、`l3_size`、`num_l3_banks`、`index_xor_shift1`、`index_xor_shift2` | 默认 5 路，总容量按下式派生。52 个 bank，数量须为正。行号异或移位 11、23 位，分别小于 64，0 关闭对应项 | LLC 与 home 映射。私有 L2 独立使用 PA[16:6] |
| `sf_num_sets`、`sf_assoc`、`l3_resident_data_extra_cycles`、`absent_flush_extra_cycles` | SF 2,048 组、25 路，组数与路数必须同时为正或同时为 0。驻留数据与无副本 flush 分别额外 14、224 拍 | home 目录与数据服务，SF 与 LLC 数据独立 |
| `private_transitions_per_cycle`、`home_transitions_per_cycle`、`l1_tbe_capacity`、`l2_tbe_capacity` | 每拍转换上限 32、4，每控制器各 256 个事务项 | 分别属于私有与 home。MESIF 的 `l2_tbe_capacity` 对应 home，不是私有 L2 填充容量 |

`cache.l3_assoc` 默认 5，板级取值范围为整数 1 至 15。`cache.l3_size` 是派生量。总容量等于路数乘以 6656 KiB，均分给 `num_l3_banks`，传给每个 bank 的容量须能整除。5 路共 33280 KiB，每 bank 640 KiB。15 路共 99840 KiB，每 bank 1920 KiB。

默认 64 B 行、52 个 bank 时，令 `line = PA >> 6`，按[行哈希](../../../src/mem/ruby/common/LLCBankHash.hh)计算 `H = line ^ (line >> 11) ^ (line >> 23)`。home 取 `H % 52`，启用按 bank 取组后，[CacheMemory](../../../src/mem/ruby/structures/CacheMemory.cc) 用 `floor(H / 52) % 组数` 选组。组数按单个 bank 的容量、行大小和路数推导，两种容量下均为 2048 组。数据和目录的分工见[LLC 与目录寻址](../doc/coherence.md#llc-与目录寻址)。

## 系统、内存和网络

| 归属与字段 | 单位、默认值、约束和消费者 |
|---|---|
| `system.cacheline_size`、`sys_clock`、`uncore_clock` | 64 B 行，当前 L1 页内预查固定该大小。核心 2.6 GHz，uncore 2.5 GHz。板级构造分别接入核心、私有控制器和 Ruby 共享端 |
| `system.housekeeping_o3`、`kvm.usePerf`、`kvm.usePerfOverflow`、`isa.tsc_frequency` | 三个布尔值默认 false。第一个决定切换后 CPU0 是否使用 O3，后两个分别控制 KVM 的 perf 计时和溢出。TSC 默认 2.6 GHz，传给 ISA 时换算成 Hz |
| `system.memory_channels`、`memory_interleaving_size` | [DDR5](../../../src/python/gem5/components/memory/ddr5_subchannel_memory.py) 用 16 个 32 位子通道，64 B 交织。RAM 容量由板级给出，默认 2 GiB。各区段不重叠，起点与大小均按完整条带（默认 1024 B）对齐 |
| `memory.mem_ctrl.static_frontend_latency`、`static_backend_latency`、`write_low_thresh_perc`、`dram.ranks_per_channel` | 各[内存控制器](../../../src/mem/mem_ctrl.cc)前后端 5 ns、12 ns，写队列低水位 0%，低于高水位。所接 DRAM 每子通道 4 个 rank |
| `network.tile_rows`、`tile_columns`、`routers_per_tile_row`、`routers_per_tile_column`、`cha_mask` | [Garnet 拓扑](../../../src/python/gem5/components/cachehierarchies/ruby/topologies/four_router_tile_mesh.py) 共 3×5 个 tile，每个必须有 2×2 台路由器。掩码 `1151760317238214079` 的置位按站号枚举，启用数必须等于 52 个 home |
| `network.core_stops`、`imc_stops` | 空列表按拓扑放置。显式站号需在拓扑内，每个 guest 核一个站号，4 个 IMC 端点均分子通道 |
| `network.router_latency`、`link_latency`、`inter_tile_latency`、`cdc_latency` | 路由器 2 拍、同 tile 和跨 tile 链路各 1 拍，跨域附加 0 拍仍须对齐接收边沿 |
| `network.ni_flit_size`、`vcs_per_vnet`、`buffers_per_data_vc`、`buffers_per_ctrl_vc`、`routing_algorithm` | 16 B/flit，每个虚网 4 个 VC，数据和控制 VC 深度为 4、1 个 flit，路由算法编号 1 选择 XY。逐跳阻塞另见[互连时序](../doc/interconnect.md) |

再检查[板级装配](README.md#板级装配)中的固定选择和外部输入。统计端点及其时钟域见[模型观测](observation.md)。
