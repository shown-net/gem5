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
| `bac`、`fetch` | 目标搜索宽度和步长按字节，FTQ 深度按目标。重复访问区域大小取二次幂，与等待同时设零可关闭这项等待 |
| `frontend.instructionBytes` | 请求块须适配缓存行。服务宽度为正的二次幂，驻留块至少比请求深度多一块 |
| `mite`、`dsb`、`ms` | [供给来源](../doc/frontend.md)分别限制每批指令数、每拍交付量、批容量和延迟。DSB 额外限制组路、条目及区域槽数。`itlbRefillRuns` 为零时可立即重新安装 |
| `branchPred` | [分支预测](../doc/branch.md)由 BTB 各层的索引、标签、替换、包含和时延共同决定。条件预测的三项历史须为正、递增，末项匹配实现的历史长度。`protectReferences` 为零时不保护间接目标项 |

### 分配、PRF 与派生存储

`rename.branchCheckpoints` 为零时取消快照限额。`mapRestoreCycles` 决定等待恢复映射的时间。立即数、合并偏移和简单 LEA 的边界控制能否投影计算。活跃标志位的观察范围受分配宽度约束。[栈引擎](../doc/rename.md#栈地址怎样跨过一次分支)单独限制偏移和指令立即数。

[X86O3CPU](../../../src/arch/x86/X86CPU.py) 在 `unproxyParams` 解析完最终覆盖后，用 ROB 槽数 R、整数信用 I、浮点信用 F 派生功能寄存器数，再供 [CPU](../../../src/cpu/o3/cpu.cc) 创建寄存器文件和记分牌。功能存储容纳内部中间值，不能反向增加 Rename 信用。

```text
numPhysIntRegs   = I + R × 16 × 4
numPhysFloatRegs = F × 8 + R × 16 × 2
numPhysCCRegs    = (I + R × 16) × 5
```

### 执行端口、服务和动作

[服务表](instructions.md)限定可用端口。合格的非访存显式动作和整数动作在预留 IQ 时[绑定端口](../doc/scheduler.md#从派发到选中)。负荷为已绑定项减去普通就绪堆成员。`executionPorts.backlogSlack` 限制相对最低负荷的差，默认 1。在合格端口中采样，同拍允许重复。实际授予还要满足[端口与服务](../../../src/cpu/o3/fu_pool.cc)的接纳间隔。`completionDelay` 和 `prfDelay` 分别延后完成和物理寄存器写入。

整数除法器分别设置商和余数的输入边延迟，每组依次对应被除数低半、高半和除数。浮点除法、平方根和 assist 将活动时间、结果延迟及重复接纳分开。详见[执行与发布](../doc/execution.md)。

`resultForwarding.paths` 为空时使用原生规则。非空时按生产者族、端口、结果种类、消费者族、端口和源序号匹配。端口和源序号用 −1 表示任意。修正允许带符号，同一输入与端口不能重复命中，实际就绪不能早于产值。

### 访存、写发布与顺序服务

| 字段组 | 生效条件 |
|---|---|
| `lsq.loadCompletionWidth`、`loadWakeupPredictionCycles`、`loadWakeupSelections` | 每拍最多完成 3 项。提示从第 4 拍开始，连续两次选择机会。机会数为零只等真值。失约消耗授予，此后该消费者等真值 |
| `addressWaitReadCredits`、`addressBankCredits` | [提前取行](../doc/load.md#一次地址发射后的请求)的每核总额度和物理行奇偶分组额度，分别为 10 和 5，均须为正。锁后取行只检查总额，普通读还检查同组在途数 |
| `splitLoad*` | 跨行读组装资源 6 项，每拍接纳 1 项，额外延迟 7 拍 |
| `storeForwardingLatency`、`storeAddressForwardLatency`、`halfWidthPartialMergeLatency` | [转发与合并](../doc/load.md#同行读写和双写合并)先确定覆盖关系。适用的地址和数据下界取较晚者。跨片组装和缓存补齐单独结算 |
| `storeCompletionCycles`、`splitStorePageLatency` | 前者约束普通可缓存写的完成通知，零取消额外限制。后者只对合格的跨页直接写生效 |
| `committedStoreLineCapacity` | 已提交写独立行缓冲上限为 16。零表示与 SQ 共用容量，普通写组每组占一项。独立行缓冲与 Checker 互斥 |
| `storePrepareLookahead` | [普通写](../doc/store.md)取得物理地址、满足顺序条件即可提前取权。默认前视 24 项，零时检查全队列。取权不发布数据 |
| `locked*BarrierLimit` | 分开约束提前取权、读访问和拆分写在未决锁定屏障下可前进的范围 |
| `ntCombineSlots`、`ntOutstandingLimit`、`ntMaxResidence`、`ntFullFenceLatency` | 写合并槽按 PA[6] 均分，须为正偶数。在途组数和驻留拍数须为正。整行接纳至屏障服务另有限时 |
| `commit.*ServiceCycles` | PAUSE、RDTSCP、LFENCE 和 MFENCE 的附加下界可单独关闭。顺序、排空和端口资格仍需满足 |

普通 RDTSC 的采样间隔和读延迟固定在 [IQ](../../../src/cpu/o3/inst_queue.cc)，`orderedTimestampServiceCycles` 只控制 RDTSCP。两者的[发射与顺序](../doc/commit.md#有序指令的来源和执行)不同。

## 地址翻译与缓存

### `mmu`

每核 ITB 与 DTB 共用 STLB 和页结构缓存。一级表容量须为路数的整数倍。SPR 的成对替换要求 DTB 为 96 项、6 路，共享二级表要求 2,048 项。具体页型和方向见 [TLB](../../../src/arch/x86/tlb.cc)。

- `next_level_hit_latency` 和 `next_level_miss_latency` 是两个分支的时限。写翻译允许提前返回时，提前量须小于写命中总延迟。取指项的复用等待可独立关闭。
- `adjacent_reads` 为零时禁用相邻翻译探测，启用时至少两次合格读。`stlb_read_probes` 控制同页读的合并，`load_walk_tail` 控制新读可跟随的时段。
- `walker` 分开计并发槽、前缀命中、每次 PTE 回复、根响应、访问位辅助和槽复用。区分[本次完成和下一次接纳](../doc/translation.md#同一次翻译的两个结束时刻)。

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
| `sf_num_sets`、`sf_assoc` | 同时为正或同时为零。目录、数据和 snoop 过滤的分工见 [MESIF](../doc/coherence.md) |
| `ordered_offcore_read_capacity`、`offcore_read_reclaim_cycles` | [私有 L2](../doc/cache.md)每组的核外需求读位置数和已返回位置的重用等待上限。默认每组 7 个，非队首返回位置最多再等 1 个核心拍，两项均须为正 |
| `l3_mru_insertion_pct` | LLC 采用 BIP，新行以 3% 概率按高优先级插入。参数为 0 到 100 的整数百分比 |
| `l3_resident_data_extra_cycles`、`l3_demand_miss_cycles` | home 的驻留数据回复额外用 25 个核外拍，首次需求读缺失查询用 18 个核外拍。两条路径分别计时 |
| `*_transitions_per_cycle`、`*_tbe_capacity` | 私有控制器与各 home 独立限制每拍协议转移和在途事务 |
| `memory_interface.channels`、`interval` | 每组相邻子通道数必须整除子通道总数。默认 4 个子通道共用命令入口，间隔为正，默认 1 个核外拍 |
| `memory_interface.request_depth`、`response_depth` | 各目录请求、应答缓冲的消息数，0 沿用无容量上限的 MessageBuffer |
| `memory_interface.response_cycles` | 从目录接纳内存应答到消息可读的核外拍数，正整数，默认 1。排队期间占响应位置 |
| `track_offcore_lines` | 跟踪物理行的核外访问历史。只参与观测 |

板级传入 `l3_assoc` 与总 `l3_size`。总容量须能按正整数 `num_l3_banks` 均分。令 `L` 为物理行号，`H` 为[行哈希](../../../src/mem/ruby/common/LLCBankHash.hh)的结果，`B` 为 bank 数，则 home 为 `H % B`。启用按 bank 选组后，组号为 `floor(H / B) % 组数`。同一映射用于检查目录和数据去向。

## 系统、内存和网络

- `system` 接收核心与 uncore 时钟，`isa` 接收独立的 TSC 频率。`housekeeping_o3` 选择管理核类型，copies 模式强制使用 O3。`kvm` 的 perf 选项只影响接管前的执行。
- [DDR5 子通道](../../../src/python/gem5/components/memory/ddr5_subchannel_memory.py)按通道数、交错粒度和本次 RAM 容量构造。控制器前后端时延与 DRAM rank 分层设置，写队列低水位须低于高水位。
- [8457C 寻址](../doc/dram.md#从物理地址到子通道)要求 16 个子通道、64 B 交织和整 4 KiB 页的内存段。每子通道 4 个 rank，每 rank 有 8 组共 32 个 bank。[参数解析](../../../configs/spr/model.py)要求每 rank 使用 8 个 x4 器件，DRAM 控制器按 64 B 突发和 8 KiB 行缓冲检查几何一致性。
- [DRAM 调度](../doc/dram.md#从排队到数据返回)固定关页并关闭省电。两种成对 ACT 间隔 `rank_pair_interval`、`bank_pair_interval` 分别为 52、34 ns，均须为正。控制器前端和返回静态时延分别为 5、10 ns。
- `memory.mem_ctrl.dram.read_buffer_size` 按突发限制 RPQ，`memory.mem_ctrl.read_return_buffer_size` 按包限制返回容量。SPR 均取 64，返回容量必须为正。前者到 CAS 发出为止，后者到回包被接纳为止。返回槽满时仍可[提前激活符合条件的 bank](../doc/dram.md#等待怎样传回核心)。
- `memory.refresh_offsets` 按子通道编号给出 16 个相对偏移。每个 rank 在 `tREFI` 内轮转四次，周期须能按 tick 四等分。准备时间 `refresh_guard` 与预充电约束取较晚者，连同 `tRFCsb` 必须能在下一次轮转前完成。
- [互连](../doc/interconnect.md)的三个协议虚网各有控制和数据链路。每个传输虚网有 `vcs_per_vnet` 个 VC，默认 8 个。每段 `ni_flit_size` 为 32 B，控制和数据 VC 深度分别为 1、4 段。
- [Garnet 拓扑](../../../src/python/gem5/components/cachehierarchies/ruby/topologies/four_router_tile_mesh.py)每个 tile 要求 2×2 路由器。`cha_mask` 的置位数须等于 home 数。显式站号须在拓扑内，每核一站，IMC 端点均分子通道。跨域附加时延为零时仍需对齐接收边沿。缓冲深度以 flit 计。
