# SPR 参数的生效位置与约束

[配置入口](README.md) · [结构参数](../../../configs/spr/microarchitecture.yaml) · [指令绑定](instructions.md) · [部件时序](../doc/README.md)

结构表使用 SimObject 字段名。数字键是向量下标，例如 `o3.branchPred.btb.levels.1.indexingPolicy.set_shift` 选择第二级 BTB。`historyLengths` 等列表是一个整体。查参数时先定位所属组件，再核对[装配过程](../../../src/python/gem5/components/spr.py)和同次运行的配置。

## 核内参数

### 宽度和阶段连接

`o3.rename.width`、`iew.dispatchWidth`、`iew.issueWidth` 和 `commit.width` 分别限制分配、派发、发射和退休。四个阶段面对的操作单位可能不同。FTQ、ROB、共享 IQ、读写队列总量及每拍预算须为正。分类容量在总量内生效，允许为零的分类见[调度器](../doc/scheduler.md#哪些等待者共享容量)。

连接延迟以核心拍计，`from*` 归接收者。组件前端通过 IDQ 与 Rename 握手。正向连接可由当拍尚未推进的接收者读取，反馈最早下一拍可见。`dispatchToSelect` 约束最早选择，`issueToExecuteDelay` 约束启动，`writebackAfterSelection` 决定选择能否赶上本拍写回。改动前先核对[核心边沿](../doc/timing.md)。

### 前端与预测

| 组件 | 约束和作用 |
|---|---|
| `bac`、`fetch` | 目标搜索宽度和步长按字节，FTQ 深度按目标。重复访问区域大小取二次幂，与等待同时设零可关闭这项等待 |
| `frontend.instructionBytes` | 请求块须适配缓存行。服务宽度为正的二次幂，驻留块至少比请求深度多一块 |
| `mite`、`dsb`、`ms` | [供给来源](../doc/frontend.md)分别限制每批指令数、每拍交付量、批容量和延迟。DSB 额外限制组路、条目及区域槽数。`itlbRefillRuns` 为零时可立即重新安装 |
| `branchPred` | [分支预测](../doc/branch.md)由 BTB 各层的索引、标签、替换、包含和时延共同决定。条件预测的三项历史须为正、递增，末项匹配实现的历史长度。`protectReferences` 为零时不保护间接目标项 |

### 分配、PRF 与派生存储

`rename.branchCheckpoints` 为零时取消快照限额。`mapRestoreCycles` 决定等待恢复映射的时间。立即数、合并偏移和简单 LEA 的边界控制能否投影计算。`projectImmediateFlags` 的观察范围受分配宽度约束。[栈引擎](../doc/rename.md#栈地址怎样跨过一次分支)单独限制偏移和指令立即数。

[X86O3CPU](../../../src/arch/x86/X86CPU.py) 在 `unproxyParams` 解析完最终覆盖后，用 ROB 槽数 R、整数信用 I、浮点信用 F 派生功能寄存器数，再供 [CPU](../../../src/cpu/o3/cpu.cc) 创建寄存器文件和记分牌。功能存储容纳内部中间值，不能反向增加 Rename 信用。

```text
numPhysIntRegs   = I + R × 16 × 4
numPhysFloatRegs = F × 8 + R × 16 × 2
numPhysCCRegs    = (I + R × 16) × 5
```

### 执行端口、服务和动作

[服务表](instructions.md)限定动作可以申请哪些端口。`executionPorts.balancePending` 控制是否在预留 IQ 时提前绑定。一次实际授予还要满足[端口实例与服务](../../../src/cpu/o3/fu_pool.cc)的接纳间隔。`completionDelay` 和 `prfDelay` 分别延后完成和物理寄存器写入。

整数除法器分别设置商和余数的输入边延迟，每组依次对应被除数低半、高半和除数。浮点除法、平方根和 assist 将活动时间、结果延迟及重复接纳分开。详见[执行与发布](../doc/execution.md)。

`resultForwarding.paths` 为空时使用原生规则。非空时按生产者族、端口、结果种类、消费者族、端口和源序号匹配。端口和源序号用 −1 表示任意。修正允许带符号，同一输入与端口不能重复命中，实际就绪不能早于产值。

### 访存、写发布与顺序服务

| 字段组 | 生效条件 |
|---|---|
| `lsq.loadCompletionWidth`、`loadWakeupPredictionCycles`、`loadWakeupSelections` | 读完成带宽、预测起点和机会数分别控制。零次选择只等真实唤醒。提示需要转发路径，失约仍会消耗授予机会 |
| `addressWaitReadCredits`、`splitLoad*` | 写地址未知时的请求与锁后独立读共用额度。跨行读另受组装资源、带宽和额外延迟制约 |
| `storeForwardingLatency`、`storeAddressForwardLatency`、`halfWidthPartialMergeLatency` | [转发与合并](../doc/load.md#同行读写和双写合并)先确定覆盖关系。适用的地址和数据下界取较晚者。跨片组装和缓存补齐单独结算 |
| `storeCompletionCycles`、`splitStorePageLatency` | 前者约束普通可缓存写的完成通知，零取消额外限制。后者只对合格的跨页直接写生效 |
| `committedStoreLineCapacity`、`retainStoreEntries` | 零行容量让写留在 SQ。独立行缓冲与 checker 互斥。逻辑 SQ 项是否保留至确认由后者决定 |
| `storePreparePoint`、`storePrepareLookahead` | [普通写](../doc/store.md)可按地址、操作数、退休许可或真正写入开始取权。前视为零时检查全队列。取权不发布数据 |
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
| `l1_*`、`l2_*` | [回填](../doc/cache.md)将登记、就绪后加入、安装和响应交付分别限流。`l1_fill_tracking_entries` 为零时不另限跟踪项。`ordered_fill_install` 改变等待安装的调度顺序 |
| `l2_return_cycles`、`private_read_*` | 传回段包含在数据响应内，满足 `0 ≤ l2_return_cycles < l2_data_response_cycles`。bank 预约、突发周转和交错重叠另计。突发数为零时只限制 bank 启动间隔 |
| `locked_*`、`peer_*`、`*_ownership_*` | 升级、取权、对端数据与内存响应分别计时。首次服务附加量与连续响应间隔独立。对应非负皮秒增量乘核心频率后就近取整，同距取偶，再加到相应拍数 |
| `sf_num_sets`、`sf_assoc` | 同时为正或同时为零。目录、数据和 snoop 过滤的分工见 [MESIF](../doc/coherence.md) |
| `*_transitions_per_cycle`、`*_tbe_capacity` | 私有控制器与各 home 独立限制每拍协议转移和在途事务 |
| `track_offcore_lines`、`l3_miss_notice_extra_ps` | 分别控制物理行历史和观测时刻。后者不延迟数据、协议或核心唤醒 |

板级传入 `l3_assoc` 与总 `l3_size`。总容量须能按正整数 `num_l3_banks` 均分。令 `L` 为物理行号，`H` 为[行哈希](../../../src/mem/ruby/common/LLCBankHash.hh)的结果，`B` 为 bank 数，则 home 为 `H % B`。启用按 bank 选组后，组号为 `floor(H / B) % 组数`。同一映射用于检查目录和数据去向。

## 系统、内存和网络

- `system` 接收核心与 uncore 时钟，`isa` 接收独立的 TSC 频率。`housekeeping_o3` 选择管理核类型，copies 模式强制使用 O3。`kvm` 的 perf 选项只影响接管前的执行。
- [DDR5 子通道](../../../src/python/gem5/components/memory/ddr5_subchannel_memory.py)按通道数、交错粒度和本次 RAM 容量构造。控制器前后端时延与 DRAM rank 分层设置，写队列低水位须低于高水位。
- [Garnet 拓扑](../../../src/python/gem5/components/cachehierarchies/ruby/topologies/four_router_tile_mesh.py)每个 tile 要求 2×2 路由器。`cha_mask` 的置位数须等于 home 数。显式站号须在拓扑内，每核一站，IMC 端点均分子通道。跨域附加时延为零时仍需对齐接收边沿。缓冲深度以 flit 计。
