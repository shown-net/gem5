# SPR 模型更新日志

[模型导读](README.md) · [版本与发布](../gem5-workflow.md)

版本号标识 SPR 模型源码，官方基点为 gem5 v26.0.0.0。下列日期按各阶段最后一笔原始改动计算。
对照历史实现时，在对应的 `spr/vX.Y.Z` 标签内阅读本页及其链接。实验结论还需核对构建、配置、输入和窗口。

## Unreleased

## 1.3.0 · 分配、发射与访存恢复

源码截止于 2026-12-30。固定标签为 `spr/v1.3.0`。本版沿用 gem5 v26 的事件队列和动态指令，调整多个部件的时序规则，因此递增 SPR 次版本号。

### 预测目标与前端供给

[分支预测](doc/branch.md)分别记录取指段起点和出口可用的时刻，为条件分支加入路径修正与备用预测。相邻目标可以在条件满足时连续交付。[DSB](doc/frontend.md) 每拍能否交付第二区域，还取决于出口、命中和下游余量。预测命中次数不能直接换算成节省的拍数。

### O3 核内推进与执行边界

保留 [DynInst](../../src/cpu/o3/dyn_inst.hh) 作为动态功能成员。前端按可见前缀交付，Rename 预留容量，ROB 接收和执行派发独立到达。调度器按当拍可用资源选择执行端口，获选动作还要通过操作数读点检查。结果转发、物理寄存器写入和完成通知可以分拍发生。详见[同拍顺序与资源归属](doc/timing.md)。

每个 SPR 核只支持一个硬件线程。读按运行时 SSBD 状态决定能否推测越过未决写，按实际读写关系[复查相依与恢复](doc/load.md)。调度器为重试重新申请名额时，先核对总容量和分类额度，无法满足时保留年轻组的占用。新旧实现的端口和推测计数需要按各自定义解释。

### 请求撤销与内存返回

[页表遍历](doc/translation.md)的最后一个请求者撤销后，已接纳的访问仍可完成。上下文有效且更新已确认的末级结果可以填入 TLB。私有缓存按每行返回时间归还读位置，合并写按实际取权的行数占用[响应带宽](doc/coherence.md)。

[网络接口](doc/interconnect.md)每个边沿采样一次。共享目录出口在可发的队首中优先选择最早到达者，重试保留原始到达时间。[DDR5 子通道](doc/dram.md)在同一 Tick 看见已归还的位置和目录仲裁结果后选择命令。

### 复用旧实验配置

- 结构参数由所属部件接收。直接配置 O3 的脚本请使用 `o3.rob.numEntries`、`o3.iew.issueWidth`、`o3.lsq.LQEntries` 等[部件字段](config/parameters.md)。[指令表](config/instructions.md)按 ISA 声明的动作角色绑定，例如进位输入为 `carry_input`。
- MITE 和 DSB 共用 `o3.frontend.redirectCycles`，默认 8 拍。去掉旧的分路重定向参数和 `adjacentDelivery` 开关。相对 1.2.0，写数据调度名额从 52 降至 40，已提交写行缓冲从 16 降至 8。
- 移除分配阶段预选端口的 `uncontestedSlack`、`backlogSlack`。端口吞吐和结果延迟仍可在[执行参数](config/parameters.md)中调整。
- [私有填充与核外读](doc/cache.md)移除 `ordered_fill_reuse` 和 `fill_reclaim_cycles`。旧的 `ordered_offcore_read_capacity`、`offcore_read_reclaim_cycles` 改为 `offcore_read_bank_capacity` 和 `offcore_read_return_cycles`，重用延迟从该行返回开始计算。移除 `combined_ownership_response_interval` 及对应的皮秒增量。

### 验证范围

本版在 x86 全系统配置下验证了单核、双核和四核窗口。用 fast 和 opt 交叉核对一组相同输入的窗口，并分别改变发射宽度、IQ 名额、写地址转发延迟、ROB 和 L2 容量，检查目标路径及无关对照。复查方法见[时序验证](doc/timing.md#怎样验证时序改动)和[整机窗口](doc/README.md#怎样确认一次全系统结果)。

引用本版时请注明工作负载和观测范围。缺页密集的首次写、内存取权吞吐和 DTLB 遍历计数仍有偏差，不能把局部机制对照直接外推为整机精度。

## 1.2.0 · 核内调度、存储系统与执行初态

源码截止于 2026-12-29。

### 执行端口与核心计数

在分配阶段[绑定执行端口](../../src/cpu/o3/port_binding.hh)，分开处理候选端口、队列位置和资源占用。
提前获得端口的动作仍需在读点取得操作数。分析一条依赖读结果的乘法时，分别看端口获授、执行启动和结果可见的拍次。
移除核内 TMA 估算器，由[核心统计](../../src/cpu/o3/core_stats.cc)直接记录动作和资源使用情况。

### 一致性、互连与内存

[模型表](../../configs/spr/microarchitecture.yaml)统一指定 97.5 MiB LLC，分为 52 个 Bank，每个 Bank 有 2048 组、15 路。
[MESIF](doc/coherence.md)细化部分写、所有权转移和回填顺序，分别处理供数和安装时机。
[Garnet](../../src/mem/ruby/network/garnet/SwitchAllocator.cc)跟踪交换授权与下游反压。
[DDR5](doc/dram.md)区分请求接纳、行准备、命令发出和数据返回，便于定位等待发生在哪一级。

### 架构恢复与微架构预热

[对象检查点](doc/checkpoint.md)保存交接发起者和地址空间。默认从 HANDOFF 交给 O3。
单工作核统计可推迟到 START 前接管，利用[功能前序](../../src/arch/x86/kvm/warmup.cc)和目标访问选择[预热状态](../../src/cpu/o3/probe/warmup.cc)。
START 仍由 O3 执行。FTC 导出继续使用 HANDOFF。

### x86 语义、译码与翻译

构建时按 XED 指令形式选择功能模板，O3、预热和观测共用[静态语义](../../src/arch/x86/spr_semantics.hh)。
[宿主译码缓存](../../src/arch/x86/decode_cache.hh)复用字节和上下文匹配的译码结果，命中不改变模拟的指令供给时钟。
ITLB 容量替换后，DSB 模板可以保留，复用前须重新确认翻译和物理块。
[相邻页探测](../../src/arch/x86/adjacent_page.hh)改按有序行对触发，时序执行与前序重建共用规则。

### 跨版本比较

- 对齐物理 LLC 容量、路数、接管点和预热方式。缺少 `handoffContext` 的旧对象检查点须重新准备。
- 复查旧 TMA 结果时保留原版计算口径。新版本直接比较[可观测的核心事件](config/observation.md)，缺失项不能按零处理。

## 1.1.0 · 功能观测与存储时序

源码截止于 2026-12-25。

### 可选 FTC 导出

[FTC 扩展](../../extras/ftc/README.md)将容器从 v1 升至 v2。沿用现有 Marker，各工作线程在自己的 START 确认身份，在 END 核对归属。
第一个 START 属于公共预热的末尾，最后一个 END 结束采集。切换和唤醒依赖跨越预热边界连续记录。
`both` 与 `stats` 沿用同一组本地窗口和共享计数，`both` 另行生成 `capture.ftc`。

### 跨拍推进与缓存行读取

[局部状态机](doc/timing.md)按阶段记录服务进度。读操作分别记录请求轮次和已覆盖的字节，服务冲突时保留尚待处理的部分。
[读路径](doc/load.md)跟踪与原请求脱离的缓存行读取。等待更早写地址时保留翻译，查找期限已过时重新检查，未完成的查找可独立重试。

### 共享缓存与 DDR5

分开处理控制消息和数据响应。LLC 使用 BIP 插入策略，需求读返回后延迟回收读位置。
[内存控制器](../../src/mem/mem_ctrl.cc)在 Bank 可以激活时重新检查排队请求。
[DRAM 接口](../../src/mem/dram_interface.cc)细化子通道选择、Bank 冲突和错开的同 Bank 刷新。

### 跨版本比较

栈引擎恢复、迟到来源、IQ 栅栏阻塞和 L1 填充服务的部分同名计数改变了触发条件。
比较前按[观测说明](config/observation.md)核对计数对象和单位。读取轨迹时单独核对 FTC 容器版本。

## 1.0.0 · SPR 全系统时序模型

源码截止于 2026-12-20。

### 全系统执行与一致性

在 gem5 v26 上接入 [x86/KVM 交接](doc/kvm.md)、SPR O3 和 Ruby。三级 [MESIF](doc/coherence.md)处理私有缓存、共享目录与跨核供数。
REP 字符串复制支持成对读取。

### 指令、访存与观测窗口

用 [XED](doc/x86.md)识别编码和操作数，细化执行动作与访存依赖，支持 RDPMC 和 LSL。
[ROI 观测](doc/roi.md)区分交接发起者与各参与线程，在各自的窗口边界记录退休状态和选定统计。

### 跨拍推进与检查点

以局部状态机记录流水级资源、操作数就绪、执行和恢复进度，活跃核心保持逐拍仲裁。
[检查点恢复](doc/checkpoint.md)复用共享内存基底，按页保存 HANDOFF 差分，在详细执行开始前恢复对象现场。

### 非临时写与系统服务

[写路径](doc/store.md)为非临时写建模合并位置与发布过程，处理 MMX 状态和 REP 行内进度。
增加 Linux 系统调用、缺页等服务观测，补入中断抑制、CLAC、STAC 和短 REP MOVSB/STOSB 路径。

### 模型表和板级入口

统一三级 MESIF 的配置与协议命名。[板级入口](../../configs/spr/fs_x86_guest.py)结合平台输入，装配
[结构参数](../../configs/spr/microarchitecture.yaml)、[指令服务](../../configs/spr/instructions.yaml)和[事件定义](../../configs/spr/events.yaml)。
外部 CPU 工程负责工作负载、运行条件和采集。阅读部件实现可从[整机总览](doc/README.md)进入。
