# 调度与发射

两条就绪的指令能不能同时发射？先看它们能用哪些端口，再看谁先选。**端口总数相同，允许哪些动作共用端口以及如何解决冲突，都会改变吞吐。** [《优化手册》表 2-3、2-4](README.md#设计依据与边界)给出了 Golden Cove 的执行资源分工，具体的仲裁策略由模型定义。

## 从派发到选中

重命名完成后，执行后端（IEW）接收指令，将需要调度的工作放入指令队列（IQ）。队列跟踪物理输入版本、生产者和可用的执行服务。共享队列有总容量，向量、算术、需求读、写地址和写数据还有各自的上限。分类可以重叠。总项有余量时，某一类仍可能先占满。

`iqMathOnlyRejects` 和 `iqStoreAddressOnlyRejects` 分别记录仅因算术或写地址分类额度而拒绝的接纳尝试。两项已计入 `iqOtherRejects`。同一批工作可能被多次拒绝，拒绝次数无法单独说明造成队列积压的依赖。

通常要同时满足三件事。指令已在队列中等待足够长，所需操作数已经就绪或符合提前选择条件，本轮仍有发射额度和适用的执行资源。调度器每拍选择一次，按年龄比较当前可见的候选。一个端口忙时，使用其他端口的年轻指令仍有机会前进。

举一个只考虑两个端口的例子。老动作 A 可用 p0 或 p1，年轻动作 B 只能用 p0。两个端口开拍都空闲。

| A 按轮转顺序选到 | B 的结果 | 当拍发射 |
|---|---|---|
| p0 | 等下一轮，p1 空闲 | 只有 A |
| p1 | 可以用 p0 | A 和 B |

整数端口选择在实际授予后才推进轮转位置。模型不会为了多发一个动作而把已经授予的 A 挪到另一端口。这项选择会改变争用，不能从公开的端口列表直接推导出来。

同一执行域的通道也有下一次接纳时间。[FUPool::matchAction](../../../src/cpu/o3/fu_pool.cc) 只有在所有可选通道都未开放时才返回 `ServiceBusy`。IQ 可以把同一服务、共享方式、端口集合且仍有驻留资格的候选保留在就绪堆里，等首个可能的服务边沿。若只有队首的输入转发受阻，还必须继续检查后面的候选。这里减少的是模拟器检查次数，端口和通道的实际授予顺序保持不变。

另一种可实验的选择是打开 `o3.executionPorts.balancePending`。此时 [IQUnit::reserve](../../../src/cpu/o3/inst_queue.cc) 给有显式服务或整数路由的非访存动作提前指定一个端口。相同边沿的分配共同读取开拍时各端口已分配、未释放的数量。[ExecutionPorts::assign](../../../src/cpu/o3/int_execution.cc) 在最小值和比它多一项的端口之间轮转。单端口动作也要记入负荷。`releaseAllocation` 在正常释放和撤销时归还这笔计数。前述两个动作即使到执行时发现 p1 空闲，也不能临时换路。

[ReadyOrder](../../../src/cpu/o3/ready_order.hh) 为独立的显式整数 ALU 动作按可用掩码分堆。已指定 p0 的动作只等 p0，其他动作仍可用 p6。各堆按最老成员的年龄合并选择。临时归还 IQ 名额时，原堆先失去整堆停止的资格。指令可能在原堆里等到再次分配，必须按入堆时保存的编号找到它，不能由后来的端口反推。

同一线程有未解除的普通 LFENCE 时，若最老候选已经在栅栏之后，更年轻的动作也不能越过。IQ 可以停止检查这段队列。端口忙、转发未到等只影响一部分候选的原因不具备这个性质。

每次给候选试探端口时，用 [ResultForwarding::Read](../../../src/cpu/o3/int_execution.hh) 指明候选端口、预计就绪的那一路、实际使用的输入掩码和本次计算。已有输入不等于能从任意端口读到。读点复核和正常选择共用 [availableAt](../../../src/cpu/o3/int_execution.cc)，实际取值还要遵守[每个源的绑定](execution.md#等待同一结果的四条指令)。

## 哪些等待者共享容量

[IQ](../../../src/cpu/o3/inst_queue.cc) 检查总量和指令实际需要的各类名额。整数与向量算术竞争共同的算术名额，向量运算仍受向量容量约束。纯访存、分支和单独的写地址、写数据动作不占算术名额。拆开的写地址和写数据各自等待各自的源，分开发射和释放。各类上限来自阻塞前驱的容量对照，不能直接相加推断物理槽数。

## 结果已排定，何时去拿端口

[核边沿](../../../src/cpu/o3/core_edge.hh)先调用 `deliver`，再调用 `scheduleReadyInsts`。一条固定期限的整数结果在第 N 拍发布，它的等待者最早可以在这一拍和独立工作共同竞争。两者都要等到获准时才占用端口、服务通道和对应的整数资源。若一个通道仍在接纳间隔内，即使物理端口空闲，也可以暂停扫描竞争同一组通道的就绪堆。其他算术资源仍可使用该端口。

## 为什么允许提前唤醒

回到[读和乘法](README.md#从一次读到依赖者退休)。等读数据写回后再开始选乘法，可能平白多等一轮。模型在合格的普通读被缓存接纳后发出预计就绪提示。默认从接纳后的第 4 拍起有两次选择机会。乘法的其他源必须已经就绪。

下图截取 `OperandProgress` 的主要 SML 转移。**提前拿到端口只取得复查输入的机会。**

```mermaid
stateDiagram-v2
    state "等输入 Waiting" as Waiting
    state "预计就绪 Predicted" as Predicted
    state "复查读点 Reading" as Reading
    state "等待真值 WaitReal" as WaitReal
    state "可参与选择 Candidate" as Candidate
    state "执行 Executing" as Executing
    Waiting --> Predicted : 收到合格提示
    Predicted --> Waiting : 提示过期
    Predicted --> Reading : 提前获授端口
    Reading --> Executing : 读到所需版本
    Reading --> WaitReal : 数据未到
    Waiting --> Candidate : 输入就绪
    WaitReal --> Candidate : 真值到达
    Candidate --> Executing : 获准并锁存
    Candidate --> Reading : 获准但仍需复查
```

读点失约时，这次端口机会已经用掉，指令留在 IQ，等到真值到达后重新竞争。若提示过期前根本没拿到端口，就没有这笔消耗。两次授予可能只启动一次乘法。

每次选择先汇合真就绪和到期提示，再按程序年龄与端口约束检查。授予中产生的新就绪留给下一轮。同一消费者仅允许一项待预测输入，重复提示不能使它入选两次。第一拍落选的消费者在提示有效期内仍可竞争。已获授却读失败的消费者进入 `WaitReal`，后续提示不能让它再次消耗端口。可用 [`loadWakeupSelections`](../config/parameters.md#访存写发布与顺序服务) 单独关闭第二拍或全部读提示。

这条预测路径只覆盖合格的整数消费者。访存、控制转移、融合成员和整数除法等另走各自的调度规则。需求读自身也会在发射后继续占用 IQ 项，保留处理重放的能力。

**实现入口**　[IEW 派发](../../../src/cpu/o3/iew.cc) · [IQ 选择与提前唤醒](../../../src/cpu/o3/inst_queue.cc) · [OperandProgress](../../../src/cpu/o3/sml/operand_progress.hh) · [端口仲裁](../../../src/cpu/o3/int_execution.cc) · [宽度与连接](../config/parameters.md#宽度和阶段连接)

[整机总览](README.md) · [执行与结果转发](execution.md) · [Load 单元](load.md)

## 提前一次选择，失约仍占端口

设一次单目的 Load 后有四条直接依赖它的整数乘法。只有一个可用的乘法端口，提示从第 3 拍开始，连续允许两次选择。以 LSQ 发送成功为第 0 拍，假设私有端在第 3 拍完成查找，没有额外排队。这是指定参数下的推演。

| 时刻 | L1 命中 | 目标行已清除，填充尚未来到 |
|---|---|---|
| 第 0 拍 | `LSQ::noteAcceptedLoad` 登记两次可能的选择 | 同左。还不知道最后的供数方 |
| 第 3 拍 | [hitRead](../../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm) 交付给 Sequencer。首条乘法凭提示拿到 p1 | `allocateRead` 登记读者。首条乘法也拿到 p1 |
| 第 4 拍 | 核心发布真值，第二条乘法按通常规则获选，首条在本轮选择之后通过读点 | 第二条凭最后一次提示拿到 p1。首条在随后的读点失约，回到 `WaitReal` |
| 第 5 拍 | 第三条获选 | 第二条失约。后续两条只能等真值 |
| 首条乘法的结果 | 从第 3 拍的授予算，按乘法的结果期限交付 | 要从下一次成功授予算。若端口没有其他工作，两次失约可能完全被访存盖住 |

第 3 拍供数为什么赶不上本次选择？[RubyPort::MemResponsePort::hitCallback](../../../src/mem/ruby/system/RubyPort.cc) 可以在当前 Tick 申请发送。[PacketQueue::schedSendEvent](../../../src/mem/packet_queue.cc) 仍把发送事件排到至少下一 Tick。[LSQ::enqueueLoadCompletion](../../../src/cpu/o3/lsq.cc) 再向上对齐核心边沿。若供数已经在边沿上，1 Tick 就足以越过它。若供数在拍中间，同一段延迟可能完全藏在对齐里。

同一路上另一个已就绪的乘法失去了一次授予机会。若后续某拍没有其他候选，它可能补回这次损失。即使末次完成推迟，按序退休也可能仍在等待更老的工作。沿着最后一次授予、结果发布和 [Commit::headServiceReady](../../../src/cpu/o3/commit.cc) 检查，可以区分局部失约与真正推迟了下一批工作这两种情况。

固定期限结果在发布后才参与普通选择。读提示失约时，[OperandProgress](../../../src/cpu/o3/sml/operand_progress.hh)把该消费者从读点送回 `WaitReal`，它必须等真值，另一名消费者仍可使用后一次提示。比较 `sharedIQ.loadHintGrants`、`secondLoadHintGrants`、实际启动和重新授予可以找出竞争消耗的机会。
