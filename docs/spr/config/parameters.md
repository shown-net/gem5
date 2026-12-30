# SPR 参数的生效位置与约束

[配置入口](README.md) · [结构参数](../../../configs/spr/microarchitecture.yaml) · [指令绑定](instructions.md) · [部件时序](../doc/README.md)

结构表使用 SimObject 字段名。数字键是向量下标，例如 `o3.branchPred.btb.levels.1.indexingPolicy.set_shift` 选择第二级 BTB。`historyLengths` 等列表是一个整体。查参数时先定位所属组件，再核对[装配过程](../../../src/python/gem5/components/spr.py)和同次运行的配置。

## 核内参数

### 宽度和阶段连接

`o3.rename.width`、`iew.dispatchWidth`、`iew.issueWidth` 和 `commit.width` 分别限制分配、派发、发射和退休。四个阶段面对的操作单位可能不同。FTQ、ROB、共享 IQ、读写队列总量及每拍预算须为正。分类容量在总量内生效，允许为零的分类见[调度器](../doc/scheduler.md#哪些等待者共享容量)。

连接延迟以核心拍计，`from*` 归接收者。组件前端通过 IDQ 与 Rename 握手。正向连接可由当拍尚未推进的接收者读取，反馈最早下一拍可见。`dispatchToSelect` 约束最早选择，`issueToExecuteDelay` 约束启动。普通读、跨行组装和完整写前递在完成服务后均按 [Select](../doc/timing.md) 发布真值。

各核独立预约最早工作边沿，等待期间补计周期。全局队列逐事件服务，网络有到期候选但全部受阻时下一拍再仲裁。

### 前端与预测

| 组件 | 约束和作用 |
|---|---|
| `bac`、`fetch` | `numFTQEntries=24` 按目标计，目标搜索宽度和步长按字节。重复访问区域大小取二次幂，与等待同时设零可关闭这项等待 |
| `frontend.instructionBytes` | 16 个在途请求、32 个驻留块和 FTQ 各自限流。顺序前瞻看 10 个 FTQ 位置，标签重叠 6 拍仅用于统计。请求块须适配缓存行，服务宽度为正的二次幂，驻留块至少比请求深度多一块 |
| `mite.decoders` | 每拍 6 个译码位置，宏融合对共用一个位置。长度改变前缀等候 `lcpCycles`，MITE 和 DSB 路径的重定向恢复分别由 `miteRedirectCycles`、`dsbRedirectCycles` 约束，默认均为 8 拍 |
| `mite`、`dsb`、`ms` | [供给来源](../doc/frontend.md)分别以 `uopsPerCycle` 计 6、8、4 个交付单位，`latency` 均为 1 拍，准备容量各为一拍输出。IDQ 容纳 144 个单位 |
| `dsb` | `numSets=64`、`associativity=8` 限定标签组与每组的行数。两个标签组共享 16 个数据项。每项 `slotsPerEntry=8`，每条连续路径的 `maxRegionEntries=5`。开启 `adjacentDelivery` 后可从第二个已就绪的区域继续交付 |
| `branchPred` | [分支预测](../doc/branch.md)由 BTB 各层的索引、标签、替换、包含和时延共同决定。条件预测的三项历史须为正、递增，末项匹配实现的历史长度。间接目标保护 `protectReferences=256` 按站点组计数 |
| `conditionalBranchPred` | `baseHistoryEntries=8192` 按表计，`baseHistoryBits=16` 为最长方向历史。`useAlternate` 允许弱预测选择较短历史。`pathCorrectionEntries=8192` 是独立修正表的总容量。两个容量各自设 0 可关闭对应扩展 |

### 分配、PRF 与派生存储

组件前端的批次启动余量直接跟随 `rename.width`，默认 6。ROB 非空时，分配前检查 ROB、IQ 总量和分类、寄存器、LQ、SQ 和分支快照。通过后按实际需求扣减。具体边界见[批次分配](../doc/rename.md#在途驻留与归还)。

`rename.branchCheckpoints` 为零时取消快照限额。`mapRestoreCycles` 默认 5 拍，可与 IEW 反馈重叠。立即数、合并偏移和简单 LEA 的边界控制能否投影计算。活跃标志位的观察范围受分配宽度约束。[栈引擎](../doc/rename.md#栈地址怎样跨过一次分支)单独限制偏移和指令立即数。

[X86O3CPU](../../../src/arch/x86/X86CPU.py) 在 `unproxyParams` 解析完最终覆盖后，用 ROB 槽数 R、整数信用 I、浮点信用 F 派生功能寄存器数，再供 [CPU](../../../src/cpu/o3/cpu.cc) 创建寄存器文件和记分牌。功能存储容纳内部中间值，不能反向增加 Rename 信用。

```text
numPhysIntRegs   = I + R × 16 × 4
numPhysFloatRegs = F × 8 + R × 16 × 2
numPhysCCRegs    = (I + R × 16) × 5
```

### 执行端口、服务和动作

[服务表](instructions.md)限定可用端口。非访存成员有发射槽和有效端口时，显式动作、整数动作、独立分支服务及向量插入和提取在[预留 IQ 时绑定](../doc/scheduler.md#从派发到选中)。同拍使用首次预留时的压力快照，取等待数与单端口绑定数的较大值。候选集合与单端口约束相交时用 `executionPorts.backlogSlack=1`，其余用 `uncontestedSlack=4`。普通动作按候选集合独立轮转，只选压力不超过最小值加容差的端口。

五个整数 ALU 与移位、慢整数、位操作和分支服务共用 `o3.executionPorts` 下的一组参数。各资源仍按端口独立计时。实际授予要满足[端口与服务](../../../src/cpu/o3/fu_pool.cc)的接纳条件，`issueInterval` 指定同一执行通道再次接纳的最短间隔。以启动拍加指令延迟为基准，`completionDelay` 和 `prfDelay` 分别延后完成和物理寄存器写入。三项均以核周期计。

整数除法器分别设置商和余数的输入边延迟，每组依次对应被除数低半、高半和除数。浮点除法、平方根和 assist 将活动时间、结果延迟及重复接纳分开。详见[执行与发布](../doc/execution.md)。

`resultForwarding.paths` 为空时使用原生规则。非空时按生产者族、端口、结果种类、消费者族、端口和源序号匹配。端口和源序号用 −1 表示任意。修正允许带符号，同一输入与端口不能重复命中，实际就绪不能早于产值。

### 访存、写发布与顺序服务

| 字段组 | 生效条件 |
|---|---|
| `lsq.loadCompletionWidth`、`loadWakeupPredictionCycles`、`loadWakeupSelections` | 每拍最多完成 3 项。普通读从缓存接纳后第 4 拍起有两次选择机会，设 0 只关闭普通提示。前递试读从等待写数据后第 4 拍起按剩余资源逐拍重试。两条路径共用起始偏移 |
| `addressWaitReadCredits`、`addressBankCredits` | [提前取行](../doc/load.md#一次地址发射后的请求)的每核总额度和物理行奇偶分组额度，分别为 10 和 5，均须为正。锁后取行只检查总额，普通读还检查同组在途数 |
| `splitLoad*` | 跨行读组装资源 8 项。首片申请和组装各有独立的每拍 1 项限额，额外延迟 7 拍 |
| `storeForwardingLatency`、`storeAddressForwardLatency`、`halfWidthPartialMergeLatency` | [转发与合并](../doc/load.md#同行读写和双写合并)先判覆盖，数据和地址分别按 4、11 拍取适用的较晚下界，半宽部分合并另加 14 拍。跨片组装和缓存补齐另计 |
| `storeCompletionCycles`、`splitStorePageLatency` | 前者约束普通可缓存写的完成通知，零取消额外限制。后者只对合格的跨页直接写生效 |
| `committedStoreLineCapacity` | 已提交写独立行缓冲上限为 8。零表示与 SQ 共用容量，普通写组每组占一项。独立行缓冲与 Checker 互斥 |
| `storePrepareLookahead`、`storePrepareLineLimit` | [普通写](../doc/store.md#何时可以提前取权)翻译完成且满足顺序条件后，在 96 项内尝试取权，近端 6 个连续同行写组还可请求私有数据。取权不发布新值 |
| `storePrepareSetLimit`、`storePrepareCycles`、`prepareWhileReadPending` | 同一 L1 组的私有数据窗口默认最多 1 个写组。未退休写从请求建立起预留 4 拍做地址准备，与翻译重叠，在合格的同址读尚未发出时可竞争取权。已发出的读保留优先权 |
| `locked*BarrierLimit` | 分开约束提前取权、读访问和拆分写在未决锁定屏障下可前进的范围 |
| `ntCombineSlots`、`ntOutstandingLimit`、`ntMaxResidence`、`ntReturnCycles` | 写合并槽按 PA[6] 均分，须为正偶数。在途组数和驻留拍数须为正。核侧返程与 home 接管应答共同决定栅栏可见时刻 |
| `commit.pauseOverlapCycles` | 首条 PAUSE 的 33 拍服务中最多 8 拍可与退休反馈前的阶段重叠 |
| `commit.*ServiceCycles` | RDTSCP、LFENCE 和 MFENCE 的服务下界分别为 25、6、18 拍。下界可关闭，顺序、排空和端口资格仍需满足 |

普通 RDTSC 的结果延迟 19 拍，采样间隔 26 拍，固定在 [IQ](../../../src/cpu/o3/inst_queue.cc)。`orderedTimestampServiceCycles` 只控制 RDTSCP。RDPMC 独立使用 `o3.rdpmcLatency=19` 和 `o3.rdpmcIssueInterval=10`。结果依赖与连续读取吞吐的区别见[发射与顺序](../doc/commit.md#有序指令的来源和执行)。

## 地址翻译与缓存

### `mmu`

每核 ITB 与 DTB 共用 STLB 和页结构缓存。一级表容量须为路数的整数倍。SPR 的成对替换要求 DTB 为 96 项、6 路，共享二级表要求 2,048 项。具体页型和方向见 [TLB](../../../src/arch/x86/tlb.cc)。

- `next_level_hit_latency` 和 `next_level_miss_latency` 是两个分支的时限。写翻译允许提前返回时，提前量须小于写命中总延迟。取指项的复用等待可独立关闭。
- `adjacent_entries` 指定[相邻翻译探测](../doc/translation.md)可同时保留的候选数，默认 4，正反向共享。设为零禁用。`stlb_read_probes` 控制同页读的合并，`load_walk_tail` 控制新读可跟随的时段。
- `walker` 分开计并发槽、前缀命中、每次 PTE 回复、根响应、访问位辅助和槽复用。数据侧启用合格缺页复核，前缀重放宽度为 2，槽复用等待 7 拍。异常入口的四次检查各 18 拍，缺页首查另有 21 拍保护期。详见[遍历时限](../doc/translation.md#同一次翻译的两个结束时刻)。

### `cache`

[三级 MESIF 构造](../../../src/python/gem5/components/cachehierarchies/ruby/mesif_three_level_cache_hierarchy.py)把私有控制器接在核心时钟域，home 接在 uncore 时钟域。这里的拍按实际接收控制器计。

[阵列初始化](../../../src/mem/ruby/structures/CacheMemory.cc)要求容量能被路数和行大小的乘积整除，组数大于 1。当前 L1I、L1D 都开启页内预查，要求 64 组、64 B 行、从位 6 开始选组、索引除数 1。L1D 的 [LRU3PLRU4](../../../src/mem/cache/replacement_policies/lru3_plru4_rp.cc) 还要求恰好 12 路。改变几何时要同时满足这些条件。

`private_read_*` 和 L1 填充参数交给私有控制器的 `Dcache`。L2 填充容量交给它的 `L2cache`。传回与锁操作定时在私有协议机上，两个响应宽度交给 Sequencer。共享数据和 SF 则在 home 的 `L2cache`，两处同名阵列分属不同对象。

| 路径 | 约束与派生 |
|---|---|
| `geometry`、`index_xor_shift*` | 组数为容量除以路数和行大小。行号异或移位小于 64，0 关闭对应项。私有 L2 使用物理地址选组 |
| `l1_*`、`l2_*` | [回填](../doc/cache.md)将登记、就绪后直接供数、安装和响应交付分别限流。安装受阻时下一拍重试 |
| `l2_return_cycles`、`private_read_*` | 传回段包含在数据响应内，满足 `0 ≤ l2_return_cycles < l2_data_response_cycles`。bank 预约、突发周转和交错重叠另计。突发数为零时只限制 bank 启动间隔 |
| `locked_*`、`peer_*`、`*_ownership_*` | 升级、取权、对端数据与内存响应分别计时。首次服务附加量与连续响应间隔独立。对应非负皮秒增量乘核心频率后就近取整，同距取偶，再加到相应拍数 |
| `memory_ownership_response_interval_ps`、`combined_ownership_response_interval_ps` | 内存取权按[队列中普通写的合并程度](../doc/store.md#普通写怎样离开核心)分摊连续响应间隔。2.6 GHz 下单写间隔为 67 拍，合并下限为 25 拍 |
| `sf_num_sets`、`sf_assoc` | 同时为正或同时为零。目录、数据和 snoop 过滤的分工见 [MESIF](../doc/coherence.md) |
| `l1_read_fill_bank_capacity`、`fill_reuse_cycles`、`fill_reclaim_cycles` | 每组 8 个位置。私有 L2 返回直接释放位置，其他完成读通常按顺序等待至少 4 拍。满组时可单独收回完成已达 128 拍的位置 |
| `request_queue_entries`、`l1i_return_interval` | 私有控制器的出站请求队列 24 项。L1I 使用树形 PLRU，数据访问 2 拍，私有 L2 取指响应 5 拍。空闲返回路径可连续接纳四行，持续返回按每行 5 个核心拍限流 |
| `ip_prefetch_depth`、`stream_prefetch_depth`、`dcu_prefetch`、`adjacent_prefetch` | 四项数据预取控制分别保留，默认深度均为 0、两个开关均关闭，与相邻页翻译探测独立 |
| `ordered_offcore_read_capacity`、`offcore_read_reclaim_cycles` | [私有 L2](../doc/cache.md)每组的核外需求读位置数和已返回位置的重用等待上限。默认每组 8 个，非队首返回位置最多再等 1 个核心拍，两项均须为正 |
| `l3_mru_insertion_pct` | LLC 采用 BIP，新行以 3% 概率按高优先级插入。无空路时按[复用证据](../doc/coherence.md)判断是否旁路。参数为 0 到 100 的整数百分比 |
| `l3_resident_data_extra_cycles`、`l3_demand_miss_cycles` | home 的驻留数据回复额外用 25 个核外拍，首次需求读缺失查询用 18 个核外拍。两条路径分别计时 |
| `*_transitions_per_cycle`、`*_tbe_capacity` | 私有控制器与各 home 独立限制每拍协议转移和在途事务 |
| `memory_interface.channels`、`interval` | 每组相邻子通道数必须整除子通道总数。默认 4 个子通道共用命令入口，间隔为正，默认 1 个核外拍 |
| `memory_interface.request_depth`、`response_depth` | 各目录请求、应答缓冲的消息数，0 沿用无容量上限的 MessageBuffer |
| `memory_interface.response_cycles` | 从目录接纳内存应答到消息可读的核外拍数，正整数，默认 1。排队期间占响应位置 |
| `track_offcore_lines` | 跟踪物理行的核外访问历史。只参与观测 |

[微架构表](../../../configs/spr/microarchitecture.yaml)固定 `l3_assoc` 为 15，总 `l3_size` 为 99840 KiB。按 `num_l3_banks` 均分到 52 个 bank，每个 bank 有 2048 组，每组 15 行，每行 64 B。令 `L` 为物理行号，`H` 为[行哈希](../../../src/mem/ruby/common/LLCBankHash.hh)的结果，`B` 为 bank 数，则 home 为 `H % B`。启用按 bank 选组后，组号为 `floor(H / B) % 组数`。同一映射用于检查目录和数据去向。

## 系统、内存和网络

- `system` 接收核心与 uncore 时钟，`isa` 接收独立的 TSC 频率。`housekeeping_o3` 选择管理核类型，copies 模式强制使用 O3。`kvm` 的 perf 选项只影响接管前的执行。
- [DDR5 子通道](../../../src/python/gem5/components/memory/ddr5_subchannel_memory.py)按通道数、交错粒度和本次 RAM 容量构造。控制器前后端时延与 DRAM rank 分层设置，写队列低水位须低于高水位。
- [8457C 寻址](../doc/dram.md#从物理地址到子通道)要求 16 个子通道、64 B 交织和整 4 KiB 页的内存段。每子通道 4 个 rank，每 rank 有 8 组共 32 个 bank。[参数解析](../../../configs/spr/model.py)要求每 rank 使用 8 个 x4 器件，DRAM 控制器按 64 B 突发和 8 KiB 行缓冲检查几何一致性。
- [DRAM 调度](../doc/dram.md#从排队到数据返回)固定关页并关闭省电。两种成对 ACT 间隔 `rank_pair_interval`、`bank_pair_interval` 分别为 52、34 ns，均须为正。控制器前端和返回静态时延分别为 5、10 ns。
- `memory.mem_ctrl.ddr5_gear` 是每个内存控制器周期的 DRAM 时钟拍数。默认为 2，影响 HCLK 与队列采样，不缩放 CAS、ACT 或刷新时序。
- `memory.mem_ctrl.dram.read_buffer_size` 按突发限制 RPQ，`memory.mem_ctrl.read_return_buffer_size` 按包限制返回容量。SPR 均取 64，返回容量必须为正。前者到 CAS 发出为止，后者到回包被接纳为止。返回槽满时仍可[提前激活符合条件的 bank](../doc/dram.md#等待怎样传回核心)。
- `memory.refresh_offsets` 按子通道编号给出 16 个相对偏移。每个 rank 在 `tREFI` 内轮转四次，周期须能按 tick 四等分。准备时间 `refresh_guard` 与预充电约束取较晚者，连同 `tRFCsb` 必须能在下一次轮转前完成。
- [互连](../doc/interconnect.md)的三个协议虚网各有控制和数据链路。每个传输虚网有 `vcs_per_vnet` 个 VC，默认 8 个。每段 `ni_flit_size` 为 32 B，控制和数据 VC 深度分别为 1、4 段。
- [Garnet 拓扑](../../../src/python/gem5/components/cachehierarchies/ruby/topologies/four_router_tile_mesh.py)每个 tile 要求 2×2 路由器。`cha_mask` 的置位数须等于 home 数。显式站号须在拓扑内，每核一站，IMC 端点均分子通道。跨域附加时延为零时仍需对齐接收边沿。缓冲深度以 flit 计。
