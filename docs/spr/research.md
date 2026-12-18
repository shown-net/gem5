# 时序规则与模型表达研究

本页集中讨论替代设计、相关文献和方法边界。已实现的路径以[SPR 模型](README.md)和对应源码为准。

执行内核、时序规则表达和真机校准的分期与依据见[阶段性研究背景与问题](#阶段性研究背景与问题)。状态机、数学模型、开源框架及其源码对应见[DSL 时序建模重构尝试](#timing-dsl-refactor)。

## Dynamatic 与动态调度

Dynamatic 是一个把 C/C++ 综合成同步动态调度电路的开源 HLS 编译器。组件通过握手，根据运行时的依赖和缓冲可用性推进。对 gem5 研究有参考价值的是握手、缓冲容量和可见时点的表达。下述性能数字来自特定 HLS 电路实验。 [Dynamatic 项目](https://dynamatic.epfl.ch/) · [作者对透明与非透明缓冲的说明](https://www.epfl.ch/labs/lap/wp-content/uploads/2020/03/JosipovicFeb20_DynamaticFromCCToDynamicallyScheduledCircuits_FPGA20.pdf#page=3)

## 它要解决的核心问题：静态调度为何失效

静态 HLS（Vitis HLS、LegUp 等）在编译期必须给每条操作分配固定时钟周期，也就是一个**对所有可能数据都保守成立的执行计划**。当循环里的控制分支或访存地址依赖运行时数据时，保守假设会直接限制流水线性能。

网站首页的例子很典型：循环中存在一个 `if` 条件依赖从数组读出的数据，条件成立时才执行 `s = s + d`。这个操作造成**跨迭代依赖**，静态工具只好给每一轮都预留空间，即使条件在大多数迭代中不成立。实测下来，这个 kernel 的循环启动间隔（II）静态为 **13**，动态方案只要 **1.1~2.3**。

动态电路的做法相反：每个部件通过**握手信号（valid/ready）** 与邻居通信，一个 token（数据）的所有前置条件满足就立即出发，调度计划在运行时根据实际数据和控制结果自行调整。它天然实现了乱序执行与流水，不需要编译期知道地址。

## 核心机制

**执行模型：带握手的同步数据流电路。** 所有数据通路部件之间靠一对双向控制信号通信，token 何时流动由局部握手决定，并非全局时钟表。它属于“弹性/延迟不敏感电路”（elastic / latency-insensitive circuits），是同步电路（有全局时钟），并非异步电路。

**控制类单元。** `fork` / `lazy fork` 复制 token，`join` 同步多路输入，`merge` 非确定性汇合，`mux` 确定性选择，`cmerge` 带控制输出的 merge，`branch` 按条件分派。这些单元共同构成“分布式控制”，取代了集中式状态机。

**缓冲放置与定容：整个流程中性能影响最大的优化。** 缓冲区有容量和透明性两个属性（透明缓冲可直通、不增加周期延迟；非透明缓冲用于切断组合路径）。Dynamatic 用 **MILP（混合整数线性规划）** 在给定目标时钟周期下同时优化三件事：最大化关键循环吞吐、最小化缓冲数量、压低关键路径延迟。环形路径上至少要有一个空槽，否则会死锁。

**LSQ（Load-Store Queue）：处理不确定访存依赖的关键部件。** 编译器能证明无冲突的访存走简单接口，证不了的挂到 LSQ。LSQ 接受**乱序访存请求**、做依赖检查、安全时发往内存、按程序序返回数据，内部还有 any-to-any bypass 网络，把 store 数据直接前递给后续同地址 load，省掉一次访存往返。这是动态 HLS 面积开销的主要来源，也是它区别于静态 HLS 能力上限的地方。

**消减“过多动态性”。** 动态性本身有代价：握手逻辑占面积、CP 变长。因此有一整条研究线专门处理这个问题。比较典型的两篇是：用**模型检验**识别并消除不必要的动态性（FPGA'23），以及用**线性规划做延迟与占用率平衡**，在动态性确实无用之处把握手逻辑退化成简单局部控制器，让电路性能对齐静态 HLS，甚至退化成静态设计。

**其他已合入主线的优化。** 推测执行（speculative dataflow，让无依赖的迭代提前执行）、资源分享（在不牺牲循环吞吐前提下共享浮点单元、省 DSP）、LSQ 定容与分配策略、精确时序模型用于频率调优。这些大多已并入默认流程。

**Dynamatic 2.0 的编译流程（MLIR 化）。** 1.0 时代是 LLVM IR + 自定义 pass + DOT 网表 + `dot2vhdl`；2.0 把中间表示换成 MLIR 的 **handshake dialect**（数据流单元和通道就是 operation 和 value），复用了 CIRCT 生态。链路大致是：`clang` → LLVM IR → 转 handshake IR → 一系列变换（内存分析、LSQ 分配、推测、缓冲放置）→ RTL backend 生成 VHDL/Verilog → Vivado 综合、ModelSim/Verilator/GHDL 仿真，另有 `visual-dataflow` 交互式电路可视化器。

作者在面向 LATTE 社区的复盘论文中讨论了 MLIR 的收益，以及 IR 定义、分析与变换、HLS 项目互操作的困难。本地保存的是 arXiv:2603.19856v1（2026-03-20）；相关经验可用于评估规则表示和自研工具链的选择。 [论文第 3–6 节](../../../../docs/research/paper/studies/related/dynamatic-mlir-2026.pdf) · [题录与版本](../../../../docs/research/paper/README.md#dynamatic-mlir-2026)

## 握手与容量在 O3 中的含义

Dynamatic 的缓冲模型区分容量、占用与数据可见的时点。对于 [IDQ 与 Rename](core.md)，发送、接收确认和空位复用也分别发生。只有接收方确认，发送方才能重新使用该槽。真机测量能约束交付宽度和阻塞现象，单凭吞吐无法确定内部握手方案。[Dynamatic 缓冲模型](https://www.epfl.ch/labs/lap/wp-content/uploads/2020/03/JosipovicFeb20_DynamaticFromCCToDynamicallyScheduledCircuits_FPGA20.pdf#page=3)

## SLICC 规则层与事件调度

在现有 Ruby 中，SLICC 描述转换、动作和资源检查。控制器通过 `Consumer` 安排唤醒，在接收时钟域的边沿消费消息，并受每拍转换预算约束。O3 也通过 EventQueue 预约活跃核心的下一边沿，核心回调内再依次执行本拍的工作。这个现状支持分别研究规则表达、核内推进和全系统时间协调。替换的范围由同刻顺序、跨域观察以及系统接口的验证成本决定。 [SLICC 生成器](../../src/mem/slicc/symbols/StateMachine.py) · [Ruby Consumer](../../src/mem/ruby/common/Consumer.cc) · [O3 边沿](../../src/cpu/o3/cpu.cc)

## 一致性控制器与乱序核的状态

| 对象 | 控制状态和数据 | 决定时序的边界 |
|---|---|---|
| Ruby 一致性控制器 | 按地址组织的协议状态、事务表、消息缓冲和资源计数 | 消息到达时间、输入优先级、阵列仲裁和每拍转换预算 |
| O3 核内组件 | 队列、资源账本、指令年龄、物理值版本及在途请求 | 依赖可用、资源取得与释放、同拍可见性、重放和撤销 |

两者都可以用局部控制状态与结构化数据表达。若把全部条目和组件的组合枚举成全核状态，验证空间会很大。局部转移仍需精确定义共享资源的仲裁，以及推测撤销、精确异常和 drain 等跨组件行为。 [MESIF 控制器及事务表](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm) · [原 GEMS 论文第 3.2 节](../../../../docs/research/paper/simulators/gems-2005.pdf)

## 实现与分析的边界

这里分别评估仿真吞吐、事件级可观测性和参数溯源。C++20 提供类型化状态和生成代码的实现载体，实际速度取决于热点中的扫描、队列操作、回调与状态访问。Agent 可以先利用现有参数、统计和探针。DSL 的额外价值要看可执行规则能否同时提供稳定的源码入口和观测定义。 [宿主耗时的观测口径](core.md) · [O3 探针源码](../../src/cpu/o3/probe)

## 规则、维护与偏差定位

- **理解成本**。旁路、资源可用和同拍唤醒等条件跨越多个位置。具名规则和真实生效点便于追踪条件、状态和结果。
- **工程维护**。参数、实现、观测和恢复路径可能存在联动。将规则交给同一来源可以减少重复维护，具体语义仍需对照。
- **偏差定位**。依赖链、压力对照、计数及其范围共同给出可观测约束。若两个候选只有内部动作不同，且对现有探针的解释一致，仍需要能区分两者的观测。

## 声明式模型的研究实例

RCPN 论文讨论 XScale 和 StrongARM 的逐拍仿真器生成。该数字适用于论文的处理器模型、工作负载与比较实现。SPR O3 的资源竞争、推测恢复和全系统交互需要自己的等价与性能对照。 [RCPN 原论文](../../../../docs/research/paper/simulators/rcpn-2007.pdf)

## DEVS 对时间推进的启发

DEVS 将外部输入、内部到期、状态转换、输出和下次变化时间定义为组件行为。它可以用来设计 O3 的组件唤醒接口。同刻到期与外部输入的裁决仍需按模型定义。当前 EventQueue 提供按时间与优先级调度的回调，O3 和 Ruby 在回调中规定各自的观察与执行规则。 [Parallel DEVS 语义](https://acims.asu.edu/modsim/devsc-reference-guide/reference-guide-3-formal-system-description) · [当前队列与组件约定](README.md)

## 用依赖、资源和时点表达局部转换

以已进入 IQ 的普通执行动作为例，发射规则可表达下列条件和效果。

```text
候选  操作已接纳，输入能在所需时点取得
授予  对当前候选和可接纳端口进行仲裁
效果  记录端口授予，更新该服务的下次接纳时间，安排结果可见
```

ROB、LSQ 等资源的接纳另有自己的边界。固定顺序和延迟的局部服务可以用标记图或时间递推分析。存在共享端口、可变回包和撤销时，状态转换需要按选定的仲裁规则处理当时的输入。 [Rename 接纳](../../src/cpu/o3/rename.cc) · [执行授予](../../src/cpu/o3/fu_pool.cc)

## 哪些模块能先动：按解耦度排

| 模块 | 可单独考察的局部行为 | 组合时需要核对的边界 |
|---|---|---|
| 功能单元与旁路 | 候选端口、接纳间隔、具名结果时间 | 实际读值、同拍选择、不同消费者的旁路 |
| 分支预测器与预取器 | 给定初始历史和输入序列的决策输出 | 推测历史更新、撤销、前端或访存反压 |
| MSHR 与填充 | 合并、预留、返回和释放 | 跨模块回复、失效与重试 |
| Rename、ROB 与恢复 | 资源守恒、年龄边界、退休与撤销 | 组接纳、精确异常、已发生的外部效果 |
| Store Buffer 与 SMT | 发布、共享资源仲裁 | 多线程交互、内存序与跨核可见性 |

事件计数可以检验其中的特定性质。带时序的局部替换还要对照输出时刻、顺序、值和资源释放。

## 规则的来源与局部对照

对已交给 DSL 的规则，由同一份声明生成执行代码和可读说明。数学分析可以估计约束范围、筛选候选、设计区分实验，也可以为确定性局部服务给出精确递推。执行驱动模型负责重现给定规则下的真实输入、仲裁、撤销和输出。两者使用一致的可观测边界。

预测器对照需要同样的历史、预测输入及更新序列。功能单元对照可以从一次发射、结果发布和消费者读值开始。维护收益可用同一项机制修正触及的独立逻辑位置来评估。

## ShimGen 的事务规格与生成目标

ShimGen 按缓存一致性保证组织跨协议事务，描述取得权限、一次性访问和撤销，以及相关作用域。论文从协议规格生成供验证的 Murphi 和供 gem5 基准使用的 SLICC，并给出 AMD APU 组合一致性的问题案例。它提供了如何让事务接口、实现和验证共享规则源的先例。 [ShimGen 第 4、5、7 节](../../../../docs/research/paper/studies/components/cache/shimgen-2026.pdf)

对于 O3，单次接纳或发布可以原子更新状态。接纳后的服务持续期、端口何时重新开放、结果何时可见和请求何时释放，可以由不同的、带时间约束的转换表达。合并事务时需要对照接口能观测到的交错。同一组局部规则可以用于生成仿真代码和有界验证模型，每个验证模型要注明保留哪些行为。

| 借鉴方法 | 可以考察的 O3 问题 |
|---|---|
| 按端口保证和作用域解释消息 | 一次授予取得了哪些资源，结果在哪个观察边沿可见 |
| 显式声明前置依赖 | 同拍到达的结果是否能参与选择，槽位在哪拍可以复用 |
| 接口上的事务边界 | 接纳、在途、发布、取消各由谁负责，哪些已发生的效果继续存在 |
| 从同一份模型生成多个目标 | 仿真代码、规则索引和局部性质检查是否一致 |

原讨论还提出了三个可继续核对的用法。

- **显式作用域**。一次读取的数据可在特定消费者中使用、Store 已退休和 Store 已对其他核可见，分别对应不同的保证。
- **约束强度**。两种候选可能提供不同的顺序保证。替换策略时，需验证目标范围内的架构值、顺序和可观测时序。
- **观察在途事务**。调试时可以按请求身份记录经过的转换，从实际状态所有者获取观测。在途观察服务于解释和核对。

ShimGen 的对称实例、事务摘要与组合验证各有适用前提。O3 中的年龄、资源竞争和推测身份需要作为数据保留。即使规则表能够复用，当前状态是否可合并仍取决于后续输入和观测。

## 局部交互与状态抽象

可以用组件边界上的接纳、授予、发布和撤销研究内部时序。若在指定输入集合中，两个状态对任意后续输入给出相同的可观测行为，则可以讨论按该观察关系合并状态。要保留授予的拍数和顺序时，这些信息也在观察范围内。同一组有限轨迹上的一致为工程对照提供证据。

将占用分成空、有余量和满，适合某些统计。若下一拍会提交两笔请求，剩余一槽与两槽会给出不同答复。精确推进仍需保留当次仲裁使用的余量、年龄或其他状态。

| 原讨论中的资源 | 可以摘要的观测 | 精确判断仍要读取的信息 |
|---|---|---|
| ROB、IQ | 空、满、是否反压 | 余量、资源人口、组接纳与回收条件 |
| 功能单元 | 空闲、忙、曾经授予 | 实际端口、下一次接纳时间和在途输出 |
| LSQ | 顺序阻塞、在途占用 | 请求身份、年龄、地址、数据与回复状态 |

## 共用规则与组件特化

以有界的流水化执行服务为例，规则可以共用「请求→授予→发布」的语义。资源声明应分别给出端口集合、每个服务的再接纳间隔和结果到期时间。下面保留早期通用规则草图的意图，使用时点关系表达局部例子。

```text
请求已接纳  输入能在规定时点取得
获得授予    记录真实端口并更新该端口的接纳时刻
结果到期    将对应的结果提交给发布规则
结果发布    达到可见边沿并取得需要的输出资源
```

某个实例还可能增加可见性条件、结果侧反压或独立的内存顺序规则。可复用的条件由接口保证确定。特化对共同不变量的影响可用定向对照或小模型检查。

<a id="activity-driven"></a>

## 可按活动推进的条件

[当前整核推进](core.md#core-wakeup)能推迟静止核心的下一次调用，也能在一次调用内跳过没有候选的 IQ 选择和没有到期记录的交付。只要还有年轻指令可发射、Store 可以排空或下一拍恢复的预算有竞争者，核心仍需继续推进。

**待研究的问题是核心有工作时，哪些部件可以不执行。** 例如 ROB 队首等 Load，IDQ 已满且 Rename 受阻，IQ 仍有可发射的指令。此时应继续仲裁 IQ。若能确定下一次信用归还、路径重定向和外部字节到达之前前端都无法行动，才可省去这段时间的前端检查。恢复时仍须遵守[同拍观察顺序](system.md)，并累计占用和等待时间。

这项优化的取舍在于，维护部件的唤醒条件也要消耗宿主时间。长时间连续等待、每几拍都有回包的并行访存、高 IPC 的计算窗口应分别比较。一个窗口中没有端口动作的拍数无法说明这些拍是否连续，也无法证明各部件同时静止。

## 局部等价性与观测边界

- **分辨时点**。若某类消费者的就绪时间属于验收边界，需比较到具体边沿。相同的完成计数可以对应不同的产出节拍。
- **保留共享关系**。旁路、SMT 仲裁和全局内存顺序都可能让局部变化传到其他组件。
- **核对状态抽象**。若确实要合并内部状态，可用保留相应带时间观测的关系来检查，例如在局部有界模型上检查互模拟。工程差分可先确认选定输入下的结果与关键不变量。
- **验证推进候选**。同输入对照接纳、授予、可见、撤销和对外消息。宿主对照记录减少的回调、少做的检查及实际耗时。

## 定义去重与状态合并

两者解决不同的工程问题。
| | 状态合并 | 定义去重 |
|---|---|---|
| 动作 | 把多个状态压成一个 | 把同一套逻辑只写一次，多处实例化 |
| 风险 | 丢失可观察行为，需要有效的等价论证 | 实例化错，需要接口约定及对照 |
| 产物 | 更小的状态空间 | 更少的重复代码 |

定义去重可以让多个实例共享同一套申请、授予、发布和撤销规则。每个实例声明端口、容量、接纳窗口、可见时点和适用的仲裁。实例的独立状态仍由各自的所有者管理。

## 指令身份、资源与观测

指令上下文适合承载程序序、推测身份和指令与结果的关联。资源所有者持有实际预留、释放及服务进度。架构结果、ROB 退休、IQ 候选和 LSU 请求有不同的生命周期。版本或 epoch 可以帮助识别失效的结果。撤销还要交代槽位回收、已发请求收尾及先前仲裁的后效。例如，现有浮点除法器取消动作时清除对应的所有者，先前接纳消耗的服务间隔与前一服务类别仍然有效。 [FUPool 撤销实现](../../src/cpu/o3/fu_pool.cc)

发布结果时，需要标明对应的物理值版本、适用消费者和合法观察时点。和耗时有关的三个量可独立检查。

- **因果次序**。哪些先前输入与授权使动作成立。
- **资源占用**。哪个资源从何时被占用，何时允许新的接纳。
- **观察时点**。结果在当前拍的哪个观察点可用，什么时候触发新的仲裁。

模型可以输出逐指令的授予、发布、重发和撤销记录。这里使用的 SPR PMU 数据主要是窗口计数，WINIC 依赖链约束特定输入到输出的时延。两边的对应关系来自受控反例、计数人口与窗口条件。直接的逐指令定位发生在模型侧。 [真机辨识方法](../../../../docs/calibration/native-characterization.md) · [WINIC 方法](https://arxiv.org/abs/2611.13978v1)

## 浮点加法的局部对照

寄存器形式 `ADDSD_XMMsd_XMMsd` 可用来检查从端口授予到消费者首次用值的路径。Intel SPR 表给该形式 2 拍延迟和 0.5 拍/条的倒数吞吐。现有 gem5 配置的 `fp_add` 名义延迟为 3 拍。启用结果转发时，执行路径允许第 2 拍求值，普通完成仍受名义时点约束。消费者按自身的执行域、端口和旁路规则决定能否提前使用结果。 [Intel SPR 指令表](../../../../docs/platforms/spr/tpt_lat-glc-server.csv) · [WINIC 依赖链对照](../../../../workloads/tools/winic/README.md#gem5-依赖链对照) · [IQ 求值与普通完成时点](../../src/cpu/o3/inst_queue.cc) · [消费者旁路实现](../../src/cpu/o3/int_execution.cc)

`ADD r64,r64` 属于整数路径。这里的 `ADDSD` 和 `MULSD` 使用现有浮点服务，端口集分别为 p1/p5 和 p0/p1。`FUPool` 已负责选择端口和维护服务再接纳时刻。可以研究怎样显式报告一次授予的候选、阻塞条件和结果，以及怎样归并现有的完成唤醒。若在每个端口只存一条正在计算的指令，并到结果完成后才恢复接纳，就会丢掉允许多个结果在途的流水化行为。延迟与接纳间隔应分别表达。 [指令形式和服务配置](../../../../configs/gem5/instructions.yaml) · [区分端口、服务与结果的实现](../../src/cpu/o3/fu_pool.cc)

当前可沿 XED 形式绑定、原生服务或 `InstructionActionTiming`、IQ 选择、结果转发和 IEW 完成来定位。这条路径的局部对照有三个具体着眼点。

1. **语义核对**。记录生产者获准发射、结果产生、消费者最早可用和消费者实际授予的时点。存在同拍竞争时一并核对先后顺序。
2. **推进核对**。只有时点及可见顺序相容的到期工作可以归并。分别测回调、局部检查和宿主时间，成功跳过的拍数只描述其中一项工作。
3. **偏差核对**。在模型中分别改变一拍旁路或端口接纳间隔，观察能否从首次不同的授予、可用或选择时点指出实际变动。依赖链与独立流约束不同的参数。

### 局部到期事件的处理

[EndpointQueue](../../src/cpu/o3/execution_batch.hh) 按绝对 Tick 保存部件内的到期记录。执行、写回和操作数复查分别在约定的观察点处理记录。每个本地队列按到期时间、指令年龄、同龄生成顺序依次处理，先摘出当前项再执行。实际端口的再接纳间隔由服务规则决定。在途动作取消后，消费者须核对请求和结果身份。[同拍执行顺序](system.md) · [动态动作发布](../../src/cpu/o3/inst_queue.cc) · [结果版本](../../src/cpu/o3/int_execution.cc)

## 阶段性研究背景与问题

研究对象是 **SPR 的执行驱动、逐拍可核对的 gem5 模型**。目标是在保留资源竞争、推测、内存反馈与精确状态的前提下，降低推进开销和理解成本，并让真机逆向发现更容易落实为可验证的模型改动。**第一阶段研究执行内核，第二阶段研究 SLICC 式时序规则源。** 真机辨识与模型核对可以从第一阶段并行展开。 [SPR 仿真设计主线](README.md)

### 从操作数参数到双阶段研究

- **指令形式与依赖端点。** XED 提供形式、操作数和宽度。具名操作数端点延迟表达直接测得的输入到输出约束，端口授予、实际读值、访存返回和发布时点由模型说明。`CVTSD2SS` 的旧目的链和转换源链可以约束外部结果，模型中的转换和合并分工需要独立证据。 [操作数边与冻结窗口](../../../../workloads/tools/winic/README.md#gem5-依赖链对照) · [WINIC 原论文](../../../../docs/research/paper/studies/components/full-core/winic-2026.pdf)
- **从局部接口走到整核。** 寄存器 ADD 和微融合内存 ADD 可用于检验功能拆分、资源人口和结果发布能否独立变化。整核设计还要解释前端交付、队列接纳、旁路、回包、撤销和退休之间的关系。 [仿真设计](README.md)
- **固定的仿真规则与离线辨识。** 运行期根据配置、初态和输入，按选定的参数、仲裁和转换规则处理依赖、竞争和外部响应。离线分析求参数范围、检验局部性质和寻找可区分的实验。 [真机辨识方法](../../../../docs/calibration/native-characterization.md)
- **共用时序定义。** 定时 Petri 网、DEVS 和同步转换可分别表达资源、交互与同拍语义。组件可以共用时序定义，同时各自维护运行状态。DSL 的语法与生成边界以执行语义及其验证为基础。

### 当前实现与研究边界

[O3 实现](core.md)记录逐拍顺序、资源归属与局部状态机。[全系统设计](README.md)记录事件顺序、时钟域及组件通信。下文保留研究问题、现有技术及拟议的规则表达，用对应实现和实测专题复核工程事实。

### 第一阶段　用局部状态转换重构执行推进

**候选基线是带时间和资源条件的状态转换。** 一个组件声明自己持有的状态和接收的输入。到达合法观察边沿后，按守卫产生转换候选，由资源所有者仲裁并提交变化。输出可以是接纳、授予、结果生效、资源释放、撤销或对外消息。每个输出带可见时点。使用普通 C++ 实现这一语义，就可以先对照现有模型，再考察推进变化。

| 数学工具 | 适合回答的具体问题 | 需要明确的边界 |
|---|---|---|
| 同步状态转换与局部定时自动机 | 本拍能看见哪些结果，恢复、重试或异常何时允许继续 | 同拍观察顺序、状态所有者、递归唤醒或同拍循环 |
| 定时 Petri 网的资源表示 | 执行槽或队列信用如何取得、持有、归还，如何核对守恒 | 实际年龄优先、端口分配及竞争结果由模型规则指定 |
| DEVS 式组件接口 | 外部输入、内部到期、同刻冲突和下次唤醒如何组合 | 消息到达与合法消费边沿，设备与核心的时间域 |
| Max-plus 或依赖时间递推 | 固定顺序、已知延迟的局部服务何时能批量算出 | 竞争顺序、反压、未知回包和撤销改变时回到确定性转换 |

例如，在顺序固定且服务无下游反压的 FIFO 中，已知请求就绪拍为 `r_i`、接纳间隔为 `II` 时，可以直接计算 `g_i = max(r_i, g_(i-1) + II)`，再按服务延迟计算最早结果到期。对于流水化单元，接纳间隔一拍与结果延迟四拍可以同时成立。实际发布若还需争结果端口，则保留独立的发布转换。数学表示也可以在模型外检查信用守恒和候选可辨识性。 [定时事件图与 Max-plus](https://www.rocq.inria.fr/metalau/cohen/documents/BCOQ-book.pdf) · [原 GEMS 论文](../../../../docs/research/paper/simulators/gems-2005.pdf)

**两项已实现的宿主优化要分别评价。** [核内到期队列](../../src/cpu/o3/execution_batch.hh)按观察点集中交付，减少独立全局事件。[整核跳拍](core.md#core-wakeup)省去静止区间的重复检查。固定占用 N 持续 Δt 拍计为 N×Δt。[TMA](../../src/cpu/o3/tma_stats.cc) 在已确认静止时沿用停等前的分配条件，其他缺少观察的周期仍保留未归因槽位。

当前改动限于 O3 推进，EventQueue 继续处理与 Ruby、设备和中断的交接。若进一步替换全局调度，需要单独说明跨时钟域的最早到达约束、同刻排序、中断、Marker、drain 和恢复。HAsim 展示了如何通过端口明确模型周期，Pipe-DBT 则在资源规格化后仍做逐拍求值，两者分别说明了接口表达与宿主推进各自可以研究。 [现有全系统交接边界](README.md) · [HAsim 第 II 节](../../../../docs/research/paper/simulators/hasim-2011.pdf) · [Pipe-DBT 第 3 节](../../../../docs/research/paper/simulators/pipe-dbt-2025.pdf) · [题录与版本](../../../../docs/research/paper/README.md#pipe-dbt-2025)

**怎样单独测量跳拍收益。** 在同一版时序规则下只改变下一边沿的预约方式，对照逐拍与按需推进的结果值、授予、发布、归还、撤销和外部消息。固定 ELF、输入、HANDOFF、ROI、采集项和宿主并发条件，分别比较 ROI、含预热的 O3 阶段和完整运行的耗时。若同时改变了仲裁与时序规则，版本间的差值只能说明合并效果。

### 第二阶段　用 SLICC 式 DSL 表达可执行的时序规则

第二阶段以已经能运行和对照的组件语义为输入。结构参数表达容量、宽度、端口集合、接纳间隔和具名端点延迟。规则表达条件、仲裁、占用与释放、同拍可见性、重试和撤销。运行前选择用于本次仿真的模型画像。给定画像、初态与输入，运行时按确定的规则产生结果。

可以先比较受限的 C++ 声明与独立文本 DSL。后者的价值取决于能否从同一规则源生成普通 C++、可读的转换表及观测索引。功能计算、值、异常和外部设备交互由明确的 C++ 接口提供。规则可见的时序和资源效果需要从声明追到实际生效的位置。GEMS/SLICC 已有由规则生成控制器和转换表的先例。ShimGen 和 Synapse 分别展示了同一规格生成验证与仿真目标，以及将协议、拓扑和策略分别表达的做法。 [GEMS 第 3.2 节](../../../../docs/research/paper/simulators/gems-2005.pdf) · [ShimGen 第 4.5 节](../../../../docs/research/paper/studies/components/cache/shimgen-2026.pdf) · [Synapse 第 IV 节](../../../../docs/research/paper/studies/components/cache/synapse-2026.pdf) · [题录与原件区别](../../../../docs/research/paper/README.md#synapse-2026)

对每一条值得暴露的机制，工程师和 Agent 需要能回答四个问题。

| 内容 | 要能查清的事实 |
|---|---|
| 真机证据 | 目标 SKU、指令形式、初态、控制变量、ROI、事件范围和原始测量 |
| 机制假设 | 解释了什么响应，有哪些仍相容的候选，什么对照可以区分它们 |
| 仿真实现 | 当前采用的参数和规则，判定在哪里发生，状态与资源由谁持有 |
| 仿真观测 | 对应转换是否触发、何时生效，模型统计与真机观测的映射及适用条件 |

这条关联可以先接入现有配置、C++ 和专题资料。旁挂方式可以开展证据核对。待规则生成进入主执行路径后，由可执行规则表达该机制的实际行为，说明和观测索引由同源定义派生。

### 真机逆向与仿真实现怎样并行

两边先共享机制名称、对照输入和可观测响应。真机侧控制一项因素，用依赖链、独立流、布局或压力变化辨识候选。工程侧沿实际发生的状态转换记录接纳、授予、发布、重发和释放，并保留事件人口、时间范围和差分语义。Agent 可以汇总候选预测并追踪模型分歧，工程师可用对应源码和实际测量复核。 [原始观测与实验设计](../../../../docs/calibration/native-characterization.md) · [CounterPoint 的反驳式校准方法](../../../../docs/research/paper/studies/components/full-core/counterpoint.pdf)

### 同拍结果发布与 IQ 选择

**结果发布与 IQ 选择之间，哪些状态或输入能使一个安静的组件必须在这一拍再次执行？** 先用 `ADDSD → ADDSD` 或一个现有的 Load 结果唤醒控制标出同拍先后和实际授予。再用同一规则比较密集活动与长等待时的推进。第一问是同拍先后从哪里来，第二问才是哪些宿主检查可以取消。这个切口能同时检验组件到期、外部输入、同拍可见性和归并的边界。后续再根据对照所得成本与可表达性，决定是否扩大到 LSQ、Rename、退休或系统事件。

<a id="timing-dsl-refactor"></a>
## 状态机算法与数学模型的 DSL：gem5 时序建模重构尝试

这份设计草图组合通用时序规则、特例约束、组件接口和代码生成。模型定义共用的接纳、等待、资源维护、发布和撤销规则，策略绑定 SPR 服务的差异。

基础理论与近年进展共同构成资料集。RCPN、定时自动机、Max-plus、BIP 和模块化原子动作提供语义基础；Dynamatic 的控制简化、CRUSH、ElasticMiter、PROMISE、xDSL 和 eqsat 提供近年算法与实现案例。论文原件只保存一份；出版题录、实际保留稿的版本及来源见[论文索引](../../../../docs/research/paper/README.md#topic-timing-dsl)。官方文档、作者工件与社区案例保留静态原件，版本和来源见[配套材料](../../../../docs/research/paper/README.md#timing-dsl-official)。网页样式、站内链接和示例的依赖仍可能需要上游网站或源码仓。

### 通用模型、特例与组件交互

一个组件可以形式化为：

\[
\mathcal C=(Q,D,P,R,T,\Pi,\Theta,O)
\]

| 部分 | 含义 | 当前 O3 对应 |
|---|---|---|
| \(Q\) | 局部控制状态 | 待授予、执行、等待回复、恢复、完成 |
| \(D\) | 结构化数据 | 指令年龄、物理值版本、地址、在途身份、到期时点 |
| \(P\) | 输入输出接口 | 候选、结果、信用、请求、回复、撤销 |
| \(R\) | 资源账本 | 端口预算、服务间隔、ROB/IQ/LSQ 预留 |
| \(T\) | 带守卫和效果的转换 | 接纳、实际读值、授予、发布、释放、重放 |
| \(\Pi\) | 交互优先级与仲裁 | 年龄、服务类别、端口选择、消息输入顺序 |
| \(\Theta\) | 时间域和观察顺序 | Tick、核心边沿、同拍写回和 IQ 选择 |
| \(O\) | 可观察效果 | 值、消息、授予与释放时点、统计贡献 |

「基类＋扩展类」对应四种操作：实例化参数、增加守卫、绑定策略、细化子模型。增加约束和增加内部状态具有不同语义；特例须声明哪些外部保证仍成立。容量、接纳间隔和结果延迟应独立表达，数据与资源只由其实际所有者维护。

~~~text
model TimedService:
    parameters: ports, interval, output_rules
    state: admitted_operations, resource_reservations
    transitions: admit, read, produce, publish, cancel, release
    contracts: resource_conservation, legal_visibility, ownership

model SprService specializes TimedService:
    bind ports_and_service_intervals
    constrain named_input_output_paths
    bind arbitration, bypass, replay_and_cancel
    refine selected_actions

interaction Grant:
    participants: IQ_candidate, service, shared_port
    require all_admission_conditions
    commit each_owner_effect
~~~

当前[动作表示](../../src/cpu/instruction_action.hh)在一次授予上组织具名输入输出、结果发布时间和架构副作用。[执行资源](../../src/cpu/o3/int_execution.hh)已有共同服务与特化。[前端服务](../../src/cpu/o3/frontend.hh)中 MicrocodeService 复用 MiteService。WINIC 输入到输出边约束依赖时延，RegisterSegments 维护组成寄存器值的多个物理来源。

### 1. 扩展状态机、定时自动机与状态机执行库

普通 FSM 描述控制状态；EFSM 增加数据与守卫；定时自动机增加时钟。转换可以写成：

\[
(q,d)\xrightarrow{e\,[G(d,x)]/U(d)}(q',d')
\]

其中 \(e\) 是输入，\(G\) 是条件，\(U\) 是状态效果，\(x\) 是局部时钟。例如执行服务：

~~~text
Waiting -- request [alive && inputs_ready && resources_accept]
        / reserve, record_grant_time --> Executing
Executing -- value_due / produce_named_value --> ValueReady
ValueReady -- completion_due / ordinary_complete --> Completed
cancel -- suppress_invalid_outputs, apply_resource_cleanup
~~~

[FUPool::grantService](../../src/cpu/o3/fu_pool.cc)检查实际端口、服务再接纳时间和旁路就绪，成功后记录授予与资源效果。[IQ 动作处理](../../src/cpu/o3/inst_queue.cc)还检查实际读点与输入可见性。显式模型可替换这些行为的重复控制框架，功能计算继续由具名 ISA 接口承担。

ADDSD 展示为什么需要多个时点：当前服务名义延迟为 3 拍，启用转发时可在第 2 拍求值，普通完成仍受名义时点约束。结果是否能被某个消费者提前使用，由消费者域、端口和旁路决定。通用模型应分别保留值产生、消费者可见和普通完成。

撤销也要保留资源后效：当前浮点除法器 cancelAction 清除所有者，但不恢复已经消耗的服务间隔，也不清除前一服务类别。特例取消规则应明确这项效果。[定时自动机原件 §2–4](../../../../docs/research/paper/studies/related/timed-automata-2004.pdf)提供时钟、互模拟、regions、zones 和 DBM；[SML 文档](../../../../docs/research/paper/studies/related/timing-dsl/official/sml-README.md)提供编译期转换表。[Boost.MSM 后端](../../../../docs/research/paper/studies/related/timing-dsl/official/msm-backend.html)的模型前端与执行后端分离可作实现参考，但状态机库本身不定义 O3 仲裁、旁路和时钟域。

### 2. 层次状态图、Ptolemy 与 Sismic

层次状态图把共同状态和模式中的特例分开。前端可用来源模式和共同交付状态表达：

~~~text
Source mode: MITE | DSB | Microcode | Recovery
Delivery: Waiting | Delivering | Backpressured
~~~

完整状态还包含各来源的在途数据与 IDQ 状态。模式切换不能自动丢弃旧来源的记录：

\[
s=(mode,d_{\mathrm{MITE}},d_{\mathrm{DSB}},d_{\mathrm{MS}},d_{\mathrm{IDQ}})
\]

Ptolemy 的 modal model 由状态机选择当前 refinement，即该模式下的子模型；Sismic 提供 Python 状态图解释、层次与并行状态、前后条件和不变量。可以把 MITE、DSB、微码的节拍和切换策略交给特例，共同的 pending、active、resident、sent、撤销后缀由流式模型维护。

这首先减少定义和理解成本，运行状态是否减少仍要另行分析。模式的 history/reset、优先转换和事件消费规则需要匹配现有观察顺序。[Ptolemy 章节](../../../../docs/research/paper/studies/related/ptolemy-modal-models-2014.pdf) · [Sismic 原论文](../../../../docs/research/paper/studies/related/sismic-statecharts-2018.pdf) · [契约文档](../../../../docs/research/paper/studies/related/timing-dsl/official/sismic-contract.html) · [电梯契约案例](../../../../docs/research/paper/studies/related/timing-dsl/official/sismic-elevator-contract.yaml)。

### 3. 定时／有色 Petri 网、RCPN 与信用守恒

Petri 网用位置、token 和转换描述依赖与资源。token 可携带年龄、物理值版本、请求身份和到期时点，避免枚举所有数据值。一个流水化服务可表达为：

\[
Request(i)+Credit(p)\rightarrow
InFlight(i,t+L)+Cooldown(p,t+II)
\]

到 \(t+II\) 返回接纳信用，到 \(t+L\) 产生结果。输入值可以通过只读依赖参与守卫；物理值不是一次使用就消失的资源 token。

[IdqCredits](../../src/cpu/o3/frontend_credit.hh) 用 `queued()` 和 `inFlight()` 记录排队与待确认的物理槽，满足下式。

\[
Free+Queued+InFlight=Capacity
\]

~~~text
enqueue(n): Free -= n; Queued += n
send(n):    Queued -= n; InFlight += n
accept(n):  InFlight -= n; Free += n
~~~

[IDQ 与 Rename](core.md)逐项握手。发送与确认在同一拍内依次发生，待确认项最多一个，确认时才归还信用。类似模型可用于 ROB、IQ、LSQ、TBE、结果口及多资源预留，计数更新由共同转换生成。

[RCPN 原件 §3–4](../../../../docs/research/paper/simulators/rcpn-2007.pdf)按指令 token、所在位置与指令类型组织转换，并预先筛选和排序候选。逆拓扑推进在满足其前提时可以减少双份状态管理；反馈环仍需保留正确的前后拍状态。共享端口、年龄、回复和撤销则继续由特例约束承担。

### 4. Max-plus、确定性时间递推与缓冲模型

Max-plus 使用最大值和加法表达同步与延迟：

\[
a\oplus b=\max(a,b),\qquad a\otimes b=a+b
\]

固定顺序、无下游反压的单服务队列可以递推：

\[
g_i=\max(r_i,g_{i-1}+II),\qquad d_i=g_i+L
\]

三个请求在 0 拍就绪、接纳间隔 1 拍、结果延迟 4 拍，授予为 0/1/2，结果为 4/5/6。宿主可直接安排这些到期，不必维护每条指令的四个中间阶段。[Max-plus 原件](../../../../docs/research/paper/studies/related/max-plus-1992-web-2001.pdf)是作者公开的 2001 Web 版，首版出版于 1992 年；定时事件图、同步和竞争的适用范围须分别判断。

当前 CVTSD2SS 动作将转换与合并分开。在已选的 4＋1 拍分解及合法观察点下：

\[
v_c=g_c+4,\quad
g_m=LegalGrant(\max(v_c,v_{\mathrm{old}},n_{p5})),\quad
v_r=g_m+1
\]

LegalGrant 保留竞争和观察点。若 p5 到 7 拍才能授予，转换在 0 拍开始、4 拍完成，最终结果可推迟到 8 拍；直接合成固定 5 拍会失去这个行为。[动作配置](../../../../configs/gem5/instructions.yaml) · [参数解析](../../../../src/collection/gem5/models/parameters.py)。

Dynamatic 在已知电路上用缓冲、延迟与占用关系优化硬件。SPR 逆向则要从观测约束仍相容的结构。可以借用其表达与分析方法，离线检查候选；重配被模拟的延迟属于模型改变，需要与单纯优化宿主执行区分。[延迟与占用平衡原件 §4–7](../../../../docs/research/paper/studies/related/dynamatic-balancing-2024.pdf)。

### 5. DEVS 与 PythonPDEVS：下次变化时间成为接口

DEVS 将外部输入、内部到期、输出和下次变化时间交给组件定义。Parallel DEVS 还声明同刻冲突转换：

\[
M=(X,Y,S,\delta_{ext},\delta_{int},\delta_{conf},\lambda,ta)
\]

ta(s) 返回距离下次内部变化的时间。服务状态只需记录在途动作和到期；端口重新开放、输入可见、回复或撤销形成新的输入与转换。

~~~text
external(request): 检查并接纳，记录到期
internal(due):     产生声明的输出，更新状态
confluent:         按模型规则处理同刻输入与到期
timeAdvance:       返回最早内部变化
~~~

[Ruby Consumer](../../src/mem/ruby/common/Consumer.cc)按接收时钟域向合法边沿取整，维护唤醒时点并提前重约，提供现有交接基线。[PythonPDEVS 原论文](../../../../docs/research/paper/studies/related/pypdevs-modular-2020.pdf)以队列和服务节点展示原子模型、组合模型与策略绑定。

O3 的下次检查还要覆盖资源预算恢复、已知依赖可见、跨拍载荷和观测边界。未知回包由实际到达事件通知。能跳过局部检查，不意味着整个核心都可停钟；其他年轻指令、写排空和退休仍可能活动。

### 6. Reactor 与 Lingua Franca：显式协调和同拍因果

Lingua Franca 用 reactor 封装局部状态，用 reaction 声明触发、读取和输出，支持将协调规则与 C/C++、Python 等计算代码分开。可以用逻辑标签表达同刻不同观察点：

\[
\tau=(t,\mu)
\]

当前 [CoreEdge](../../src/cpu/o3/sml/core_edge.hh) 规定执行、写回、IQ 选择、操作数复查和退休的顺序。选择前写回可以影响本拍选择。新授予产生的即时动作在本拍复查阶段处理，已经结束的选择不再重开。下列标签描述这三个观察点。

~~~text
(10, writeback):  publish_value
(10, iq_select): read_visible_inputs_and_arbitrate
(10, validate):   process_new_same_tick_action
~~~

标签须对应回调内顺序、事件优先级及全局 EventQueue 的同桶后入先出。不能因为 Tick 相同就回退已经结束的选择。声明连接和反应依赖可以生成调用顺序与唤醒关系。[确定性并发原件](../../../../docs/research/paper/studies/related/lf-concurrency-2023.pdf)的 Savina 案例研究 reactor 运行时，其收益不能用于推算当前 O3 的加速比。

[Modal Reactors](../../../../docs/research/paper/studies/related/modal-reactors-2023.pdf)补充模式切换、暂停和恢复。实际支持受目标语言与版本限制，见[目标矩阵](../../../../docs/research/paper/studies/related/timing-dsl/official/lf-targets.html)、[模式文档](../../../../docs/research/paper/studies/related/timing-dsl/official/lf-modal.html)及[社区示例](../../../../docs/research/paper/studies/related/timing-dsl/official/lf-examples-README.md)。

### 7. BIP：行为、交互与优先级分别声明

BIP 以局部行为、连接器交互和优先级构造系统。一次授予可以写成：

\[
Enabled(Grant_i)=Ready_{IQ}(i)\land Accept_{FU}(i,p)
\land Available_{Port}(p)
\]

~~~text
interaction grant:
    IQ.remove_candidate
    Service.record_admission
    Port.consume_budget
    Observer.record_grant
priority: bind_current_arbitration
~~~

共同交互生成各所有者的效果，年龄和端口选择由策略绑定。[FUPool](../../src/cpu/o3/fu_pool.cc)中合并 Store 同时消耗地址与数据带宽，也是多资源交互。

[Rename](../../src/cpu/o3/rename.cc)的组接纳要求成员齐备，检查 ROB/IQ 等资源，并在实际接纳后预留。可以声明一个 admission 交互，各消费者仍保留独立的条目人口、延迟与释放边界。BIP 的共同动作不意味着所有资源同拍归还。[BIP 原件 §2–3](../../../../docs/research/paper/studies/related/bip-rigorous-design-2012.pdf) · [语言](../../../../docs/research/paper/studies/related/timing-dsl/official/bip-language.html) · [C++ 生成后端](../../../../docs/research/paper/studies/related/timing-dsl/official/bip-compiler.html)。

### 8. 带守卫原子动作、Bluespec 与资源冲突分析

一个动作可声明为 \(a=(G_a,R_a,W_a,E_a)\)：守卫、读取、写入及资源效果。writeback 写物理值，select 读取物理值并使用端口；若允许本拍旁路，规则应建立 writeback 在 select 前的观察关系。

[模块化调度原件](../../../../docs/research/paper/studies/related/bluespec-scheduling-2004.pdf)给出从被调用模块的方法约束推导调用方调度与连接逻辑的方法。保守的读写与资源冲突分析，可以减少无关动作之间的依赖，并为共享资源生成实际仲裁。隐藏在任意回调中的效果需要声明或保守处理。

[Pipe-DBT 原件 §3](../../../../docs/research/paper/simulators/pipe-dbt-2025.pdf)用 read/write/occupy 描述阶段资源，并生成冲突表。O3 还需增加物理版本、消费者旁路、动态授予、年龄和撤销。

[开源 BSC 原件](../../../../docs/research/paper/studies/related/bluespec-open-source-2021.pdf)展示编译器与可复用处理器实现；[Flute](../../../../docs/research/paper/studies/related/timing-dsl/official/flute-README.adoc)和[Toooba](../../../../docs/research/paper/studies/related/timing-dsl/official/toooba-README.md)分别提供流水线和乱序核社区案例。它们说明规则化组件可以组织真实处理器设计，移植到 gem5 的功能、时间和设备接口仍需另行定义。

### 9. SLICC、Synapse 与 ShimGen：抽象规格生成具体 FSM

当前 MESIF L2 的具体例子是：

~~~text
(NP, L1_GETS) -> ISS:
    allocate_block, record_sharer, allocate_TBE
    issue_memory_fetch, pop_request

(ISS, Mem_Data) -> MT_MB:
    write_data, send_response, release_TBE
    pop_response, wake_resource_waiters
~~~

[协议源码](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm)已有转换与动作；[SLICC 生成器](../../src/mem/slicc/symbols/StateMachine.py)还生成输入优先级、每拍转换预算和再次唤醒。它是「规则生成实现」的现有入口。

[Synapse 原件 §IV–VI](../../../../docs/research/paper/studies/components/cache/synapse-2026.pdf)将 client、manager 和 caching policy 分开，使用状态／消息的操作、数据与一致性属性：

\[
S\langle Op,Data,Coh\rangle+
M\langle Op,Data,Coh\rangle\rightarrow S'
\]

协议、策略和拓扑经抽象控制器生成具体 SLICC。[ShimGen 原件 §3–5](../../../../docs/research/paper/studies/components/cache/shimgen-2026.pdf)按事务语义保证构造跨协议接口并生成兼容后端，适用范围包括其声明的目录协议及作用域。

对 O3，可按输入保证、资源取得、结果保证、可见作用域和取消责任组织抽象动作。协议生成中的标签与组合证明提供方法先例，SPR 时序、内存序和具体事务仍要由输入规则承担。

### 10. CIRCT、IRDL、xDSL 与 C++20／Python 实现载体

IR 是框架能查询和变换的模型表示。候选操作包括 grant、read、compute、publish、release、cancel；每项显式携带对象身份、资源效果和时点。

~~~text
通用模型＋特例
    -> typed action/resource/time IR
    -> guard analysis, specialization, verification
    -> transition tables, wakeup dependencies, due processing
    -> native C++ execution
~~~

[IRDL 原件](../../../../docs/research/paper/studies/related/irdl-2022.pdf)定义 SSA IR 的操作、类型、属性和结构约束；[xDSL 原件](../../../../docs/research/paper/studies/related/xdsl-sidekick-2024.pdf)通过 Python 与共享文本 IR 连接原型和生产框架。本地 xDSL 稿为 arXiv v3，后续 CGO 2025 题录单独注明。IRDL 结构检查并不自动证明 O3 的资源、取消与时序性质。

CIRCT FSM 提供显式状态、变量和转换，可分别降低到 Core、SMT 和 SystemVerilog。 [Core 降低案例](../../../../docs/research/paper/studies/related/timing-dsl/official/circt-fsm-to-core.mlir) · [SMT 案例](../../../../docs/research/paper/studies/related/timing-dsl/official/circt-fsm-to-smt.mlir) · [操作文档](../../../../docs/research/paper/studies/related/timing-dsl/official/circt-fsm.html)

当前 gem5 用 C++20 编译。concepts 检查策略接口，模板与 constexpr/consteval 特化固定规则，variant 表达局部状态，coroutine 可表达有明确暂停点的过程；它们不替代时间和所有权语义。Python 的类型化类、dataclass 与模式匹配适合模型构造和变换，动态指令主路径可由生成的 C++ 执行。[SConstruct](../../SConstruct) · [xDSL 约束](../../../../docs/research/paper/studies/related/timing-dsl/official/xdsl-constraints.html) · [2026 LLVM Python/IRDL 报告](../../../../docs/research/paper/studies/related/timing-dsl/official/llvm-python-irdl-2026.pdf) · [Dynamatic MLIR 经验](../../../../docs/research/paper/studies/related/dynamatic-mlir-2026.pdf)。

### 11. 状态等价、分区细化、对称性和偏序约简

先声明观察集合 \(O\)，再讨论状态是否可合并：

\[
s_1\sim_Os_2\iff
\forall I,\ Trace_O(s_1,I)=Trace_O(s_2,I)
\]

O 可以包含值、授予与发布时点、资源释放、撤销、对外消息和统计贡献；I 是接口允许的后续输入。分区细化从相同观察分组，再按守卫、时延和后继分组拆分。定时互模拟检查动作与经过的时间；对称性检查资源实例的可重命名关系；偏序约简减少验证时等价的独立交错。

| 候选简化 | 必须保留的区别 |
|---|---|
| Stage1/2/3/4 变成 Executing(due) | 精确 due、已读输入、可能的副作用与取消 |
| 复用同类服务转换表 | 每个实例的实际端口、账本和在途输出 |
| 重命名内部请求槽位 | 年龄、请求关联、物理值版本和所有权 |
| 合并独立到期工作 | 可观察先后，以及回调中新插入事件的全局顺序 |
| 摘要 ROB 空／未满／满 | 当次组需求、精确余量和回收边界 |

相同 CPI、相同计数或一组探针一致，只说明当前观测没有区分候选。定义去重、状态合并与真机候选等价是三个不同问题。[定时自动机 §2–4](../../../../docs/research/paper/studies/related/timed-automata-2004.pdf) · [EventQueue](../../src/sim/eventq.cc)。

### 12. 近年算法：证明冗余、挖掘不变量与等式饱和

**Dynamatic 控制简化与归纳不变量。** FPGA 2023 通过模型检查证明不存在特定动态情形，例如：

\[
AG(valid\Rightarrow ready)
\]

即有 token 时总能接纳，可以移除相应 ready 计算；触发等价还可以消除重复 valid 逻辑。ICCAD 2023 通过适合 HLS 数据流的归纳不变量提高证明扩展性。用于 O3，可以研究特定画像中的恒真接纳条件或等价唤醒，而证明须覆盖该画像的允许输入。[控制简化原件](../../../../docs/research/paper/studies/related/dynamatic-dynamism-2023.pdf) · [归纳不变量原件](../../../../docs/research/paper/studies/related/dynamatic-invariants-2023.pdf)。

**CRUSH 的共享资源与信用。** CRUSH 2025 使用信用和输出缓冲解耦共享服务的操作，避免共享引入的依赖环和死锁。可研究 IQ/FU/结果口之间是否存在不必要的整体占用，分别表达接纳、计算和输出持有；改变服务竞争属于时序策略调整，需要对照。[CRUSH 原件 §3–5](../../../../docs/research/paper/studies/related/crush-2025.pdf)。

**PROMISE 的 trace-to-proof。** PROMISE 2025 从仿真状态挖掘候选不变量，再用模型检查验证；反例补回状态集以修正候选。可以用于寻找跨组件字段关系和编码冗余，例如 available＋reserved＋occupied＝capacity。模型轨迹中的候选不能直接成为真实硬件保证。[PROMISE 原件 §IV–V](../../../../docs/research/paper/studies/related/promise-2025.pdf) · [作者实现](../../../../docs/research/paper/studies/related/timing-dsl/official/promise-README.md)。

**ElasticMiter 的延迟不敏感等价。** ElasticMiter 2025 比较合法接口上的 token 序列，证明数据流图重写的功能等价。相同序列可以在不同拍产生；对 O3，可用它的接口上下文与序列比较思想检查功能，再对照具体授予、发布、信用和撤销时点。其原始等价定义不能直接作为逐拍等价结论。[ElasticMiter 原件 §3–4](../../../../docs/research/paper/studies/related/elasticmiter-2025.pdf)。

**eqsat 的表达式等价类。** eqsat 2025 在编译器 IR 中表示 e-graph/e-class，使多个等价表达保留到成本提取阶段。可以优化纯时间表达：

\[
\max(\max(r,p),v)\equiv\max(r,\max(p,v))
\]

并特化已知参数。表达式等价类与动态状态等价类不同；端口效果、观察点和取消不能只按代数式删除。[eqsat 原件 §3–4](../../../../docs/research/paper/studies/related/eqsat-2025.pdf) · [固定版本示例](../../../../docs/research/paper/studies/related/timing-dsl/official/xdsl-eqsat-identity.mlir)。

**SMT、约束求解与时序监测。** 可以离线检查 \(G_{special}\Rightarrow G_{base}\)、守卫是否互斥、资源守恒和局部时间约束。整数规划可筛选容量、间隔或结构候选，目标必须注明是硬件模型选择还是宿主成本优化。RTAMT 提供离散／稠密时间 STL 监测与有界未来性质，适合检查模型轨迹。[Z3](../../../../docs/research/paper/studies/related/timing-dsl/official/z3-README.md) · [RTAMT 原件](../../../../docs/research/paper/studies/related/rtamt-2020.pdf) · [实现](../../../../docs/research/paper/studies/related/timing-dsl/official/rtamt-README.md)。

### 替换场景与两条研究工作流

| 场景 | 通用模型与特例 | 可外置的交互 | 真机侧可独立推进的问题 |
|---|---|---|---|
| ALU/FPU/转换/除法 | 定时服务＋具名动作图＋旁路策略 | 授予、实际读值、发布、间隔、取消 | 操作数路径、独立流、端口压力、消费者差异 |
| MITE/DSB/微码/IDQ | 流式信用＋模式细化 | 组交付、反压、来源切换、撤销后缀 | 布局、交付人口与节拍、供给和反压响应 |
| LSU 请求与前递 | 请求响应事务＋地址／数据依赖 | 等待、保留请求续走、重新取得服务、回包收尾 | 早晚地址、别名、数据就绪、部分前递 |
| Rename/ROB/IQ/PRF/LSQ | 有序账本＋多资源 admission | 成员齐备、共同预留、不同边沿释放 | 容量拐点、组接纳、退休信用与恢复 |
| 缓存控制器 | 抽象协议＋拓扑＋策略 | 事务、权限、填充、TBE 与唤醒 | 数据来源、目录压力、缓存状态与协议候选 |

[LSQ 保留请求恢复](../../src/cpu/o3/lsq_unit.cc)提供一个特例：请求和地址仍有效时直接续走，翻译失效时重新安排。共同事务可维护等待集合、通知和取消，地址与内存序策略决定具体转换。

真机侧维护条件化先验、候选及区分输入；仿真侧维护通用契约、特例执行和观测。共同规则连接「测量约束→模型假设→转换→观测」。现有依赖链约束特定端点，PMU 主要是窗口计数，不能凭聚合量重建完整逐指令轨迹。[真机辨识方法](../../../../docs/calibration/native-characterization.md) · [操作数边与冻结窗口](../../../../workloads/tools/winic/README.md#gem5-依赖链对照)。

对照要分别回答：当前 C++ 与显式参考规则是否一致；同一规则的参考推进与优化推进是否一致；模型预测与真机观测是否相容。统计也是观察效果：占用恒定可按区间累计，但当前 TMA 会把缺少 Rename 观察的周期计入未归类槽位，不能只补总周期。[TMA 实现](../../src/cpu/o3/tma_stats.cc)。

局部替换可先覆盖上述服务与事务。扩大到整套 O3 时，功能计算、精确异常、推测恢复、外部请求所有权、drain 和 checkpoint 都需有接口契约。EventQueue 仍可承担与 Ruby、设备及中断的交接。

### 分区推进的补充检索线索

Timing enclaves for performance in Lingua Franca（FDL 2024，DOI 10.1109/FDL63219.2024.10673834）与 Automating Timing Enclaves for Reactive Programs in Lingua Franca（MCSoC 2025，DOI 10.1109/MCSoC67473.2025.00013）讨论分区调度。 [2024 作者来源](https://cfaed.tu-dresden.de/files/Images/people/chair-cc/publications/2409_Robledo_FDL.pdf) · [2025 作者来源](https://grk2767.tu-dresden.de/files/Images/people/chair-cc/publications/2512_Robledo_MCSOC.pdf)
