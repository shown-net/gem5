# 模拟时间、队列与互连

## 模拟时间与组件通信

[CPU::tick](../../src/cpu/o3/cpu.cc) 在核心边沿依次推进前端、Rename、IEW 与 LSQ、Commit，随后推进 TimeBuffer。
[IDQ 与 Rename](core.md)在同一拍握手。
Rename 到 ROB 和 IEW 的[缓冲偏移](../../../../configs/gem5/microarchitecture.yaml)分别为 1 拍和 2 拍。
执行结果、外部响应和中断在各自的时点到达，能否影响本拍取决于消费者的观察顺序和剩余预算。

### 同一个 Tick 中能看到什么

同一 [EventQueue](../../src/sim/eventq.cc) 每次取出
`(Tick, priority)` 最小的事件，同键后入先出。回调执行到返回才重新取队首。
[事件优先级](../../src/sim/eventq.hh)只对还在排队的事件排序。

| 优先级 | 工作 | 观察条件 |
|---:|---|---|
| 0、1、2 | [整数值、完成、PRF 写回](../../src/cpu/o3/int_execution.cc) | 值就绪时可唤醒依赖者。完成与写回同刻时由写回一并处理 |
| 49 | [TimedAction](../../src/cpu/o3/inst_queue.cc) 的到期步骤、核内到期唤醒 | 显式动作获准后在当前 Tick 预约首步。后续读取、发布或重授予按实际条件推进 |
| 50 | [核心 tick](../../src/cpu/o3/cpu.cc) | 写回先于 IQ 选择，选择前已知的结果可以影响本轮仲裁 |
| 51 | [整数提前读](../../src/cpu/o3/int_execution.cc) | 在授予的下一核心边沿，等本次 CPU 回调返回后复查输入与端口路径 |
| 90 | [通用多拍 FUCompletion](../../src/cpu/o3/inst_queue.cc) | 在 `clockEdge(evaluation_latency - 1)` 到期，将指令放回执行队列 |

假设 T 时刻已有一个 49、一个 CPU 50 和一个 FU 90。CPU 在 IQ 选择时依次授予
两个显式动作 A、B，二者都把首步预约到 T，且没有其他事件插队。

| 实际服务顺序 | 原因 | 对 T 的选择意味着什么 |
|---|---|---|
| 原有 49 | 开始时已在队首 | 若已按规则发布，可供后续 CPU 观察 |
| CPU 50 | 从队列摘下后同步执行到返回 | 此时完成本拍 IQ 选择，A、B 尚未运行 |
| B 49 → A 49 | 返回后重取队首，同键后入先出 | 不能让刚产生的信号倒推本拍选择 |
| FU 90 | 剩余事件中轮到该优先级 | 放回执行队列，等待后续执行阶段 |

[EndpointQueue 与 ExecutionBatch](../../src/cpu/o3/execution_batch.hh)
只合并同一同步队列、同类、同键且在桶首连续的记录，仍按上述次序处理。
处理 B 前，余下的 A 在队列中保留位置。若 B 的回调新插入优先级更高的事件，
或在相同键上插入 C，批回调会交回控制权。后一种情况下，顺序为 B、C、A。

`executionEndpoints` 计处理的到期记录，`executionCallbacks` 计进入批回调的次数，
`executionPreemptions` 计提前交还控制权的次数。
[Root.eventq_stats](../../src/sim/Root.py) 默认关闭，
开启后另计主事件队列的回调、插入和摘除。以上计数不能直接换算为宿主耗时。

## 请求与响应的所有权

[timing 端口](../../src/mem/protocol/timing.hh)的 `sendTimingReq` 返回值只说明本次发送是否被接纳。一次普通读可沿 [LSQRequest](../../src/cpu/o3/lsq.cc)、[RubyPort](../../src/mem/ruby/system/RubyPort.cc) 和 [Sequencer](../../src/mem/ruby/system/Sequencer.cc) 跟踪各片段。

| 边界 | 谁保留未完成工作 | 下一次允许做什么 |
|---|---|---|
| 请求被拒 | 请求发送端保留未接纳的包 | 等 `recvReqRetry` 再尝试，仍可能被拒。已成功送出的片段不能重发 |
| 请求接纳 | 接收端承接处理，发端保留关联请求与等待身份 | 接收端按服务规则处理。核内撤销不自动取消已经发出的协议动作 |
| 响应被拒 | 响应发送端持有待送响应 | 等 `recvRespRetry` 再发送。具体端口若保证接纳，就没有本分支 |
| 响应接纳 | 接收端负责汇合、丢弃过期结果或等待返回口 | 由[核内结果服务](core.md)决定可见时间，不再重发同一响应 |

[LSQ::recvTimingResp](../../src/cpu/o3/lsq.cc) 处理数据和随包失效后结清该片段并返回 `true`。
[Load 完成宽度](../../../../configs/gem5/microarchitecture.yaml)用尽时，结果留在核内排队，上游可以释放响应。
本地端口或 bank 不足时，IQ 保留重试请求，IEW 继续推进。下游拒收时才等 `recvReqRetry`。
drain 还须计入未送包、已接纳请求、待重试响应和撤销后的迟到回包。

### 从 Ruby 消息到接收边沿

[MessageBuffer](../../src/mem/ruby/network/MessageBuffer.cc) 保存消息可用时刻和队列顺序。若 [Consumer](../../src/mem/ruby/common/Consumer.cc) 已预约 T+8，又收到 T+2 的唤醒，它会提前重约并保留 T+8。控制器醒来后，实际消费仍取决于输入优先级、同址状态、事务表项（TBE）、转移预算和输出空间。参见[共享授权与回退](coherence.md)。

用接收域的 `clockEdge` 把当前时间对齐到边沿，随后计入服务延迟。[NetworkBridge::scheduleFlit](../../src/mem/ruby/network/garnet/NetworkBridge.cc) 还限制相邻预约的发送间隔。用 Tick 表示，在该桥上有

`send = max(接收方 clockEdge(传输延迟 + 已启用的 CDC 延迟), 上次预约发送 + 接收域一周期)`。

设接收域边沿为 100、104、108、112，两个 flit 先后在 101、102 到桥，附加总延迟均为一接收周期且此前空闲。两笔的边沿下界同为 108，第二笔因桥已预约 108 而排在 112。这里的整数只说明取整与争用，实际计算采用对象的时钟与相位。额外 CDC 为零也可能有这两类等待。

## Garnet 互连、时钟域与内存

发送端网络接口（NI）把消息拆成 flit，逐跳争用输出端口、虚通道（VC）与链路。[接收 NI](../../src/mem/ruby/network/garnet/NetworkInterface.cc) 收到尾 flit 后，还要等 Ruby 缓冲有空位和该输入端口有本拍交付名额，才把整条消息入队。入队时指定一个 NI 周期的延迟。因此 RFO 的最后一份 ACK 到达 NI 后，控制器仍可能在等。

| 对象 | [接线与参数](../../../../configs/gem5/microarchitecture.yaml) | 参数的解释 |
|---|---|---|
| 拓扑与端点 | 3×5 tile、每 tile 2×2 router 的 6×10 候选 mesh，保留 52 个活动 home 的编号与候选位置，按每核一个 private、各 LLC/home、内存目录、DMA 的角色落点。复用 Garnet mesh 和 XY 路由。 | 接线从实际私有控制器组、home、内存目录及 DMA 列表分配 stop、NI 与时钟。地址选 home 与请求者从哪个 stop 注入分别核对。 [拓扑源码](../../src/python/gem5/components/cachehierarchies/ruby/topologies/four_router_tile_mesh.py) |
| 路由与缓冲 | router 2 uncore 周期，每条相邻链路和跨 tile 链路 1 uncore 周期。16 B/flit，每 vnet 4 个 VC，数据 VC 深度 4 flit、控制 VC 深度 1 flit。 | 路由服务、peer 数据发送与半宽合并分别由模型参数约束。热点位置与地址到 home 映射须用本机流量约束。 |
| 核心与 uncore | 核心及私有参与者采用核心域，home、路由器及目录端采用 uncore 域。[频率](../../../../configs/environment.yaml)分别为 2.6 GHz、2.5 GHz。跨域 flit/credit 经桥按接收方边沿对齐，额外固定 CDC 延迟设为 0。 | 桥受上一笔已预约发送的时刻、接收边沿和可用带宽约束。私有端响应到达核心域后仍须竞争返回口。 [跨域桥](../../src/mem/ruby/network/garnet/NetworkBridge.cc) |
| 内存目录与子通道 | 按 `board.get_mem_ports()` 的实际端口归并地址范围，内存目录接 `memory_out_port`。复用 gem5 `MemCtrl` 和 16 个 32-bit DDR5-4400 子通道，64 B 交织，当前模型 `PA[9:6]` 选子通道。 | 本机每路 8 个 64-bit 通道，理论总带宽 281.6 GB/s。模型每子通道 4 个逻辑 rank，guest 内存 2 GiB。52 home、内存目录数量、物理 DRAM 通道各有独立含义。[内存构造](../../src/python/gem5/components/memory/ddr5_subchannel_memory.py) · [MemCtrl](../../src/mem/mem_ctrl.cc) |

候选拓扑与参数需分别约束。比较目录流量与网络争用时，按[协议消息分类](coherence.md)区分请求注入、应答传输、控制器接纳和核内解除等待。端到端延迟相近仍可能掩盖分段偏差。参见 [Ferrer 等，§5.1、图 8–9](../../../../docs/research/paper/studies/calibration/gem5-coherence-characterization-2025.pdf)。

### 缓冲信用与内存阻塞

[OutputUnit](../../src/mem/ruby/network/garnet/OutputUnit.cc) 收到 credit 就增加该 VC 的空位，只有携带释放信号才把 VC 标为空闲。深度 4 的 VC 传送一个 5 flit 包时，第 5 个 flit 至少要等一次空位归还。若它只缺本拍到达的 credit，[Router](../../src/mem/ruby/network/garnet/Router.cc) 先收 credit 再仲裁，本拍即可参选。[发送 NI](../../src/mem/ruby/network/garnet/NetworkInterface.cc) 先选输出再收 credit，要等下次选择。

MemCtrl 的[读容量](../../src/mem/mem_ctrl.cc)计入响应队列。若读缓冲已满且上游有读被拒，旧读[响应出队](../../src/mem/mem_ctrl.cc)即可触发 `sendRetryReq`，即使下一条 DRAM 命令尚未获准。

[MemCtrl 前后端延迟](../../../../configs/gem5/microarchitecture.yaml)分别为 5 ns 和 12 ns。由写队列直接满足的读与访问 DRAM 的读分开统计。后者还受 rank、bank、行状态、读写切换和总线仲裁约束。[刷新](../../src/mem/dram_interface.cc)需等待在途访问排空、按需预充电并等到刷新期结束。排队、刷新阻塞、实际服务和响应返回各有独立时点。

### DRAM 刷新相位

[DDR5 子通道](../../src/python/gem5/components/memory/ddr5_subchannel_memory.py) 按 64 B 线性交织。设通道数为 C，每通道 R 个 rank。编号 c、r 的初始相位序号为 `(c × R + r × (C + 1)) mod (C × R)`。从首个 `tREFI − tRP` 期限提前相应比例，后续由 [DRAMInterface](../../src/mem/dram_interface.cc) 的刷新状态机推进。通用内存接口沿用原有初始化。

### 冻结与恢复

KVM 在 HANDOFF 停止，保存体系结构状态和相对共享内存的差分。恢复进程在队列 0 上实例化，首次推进前切换 O3。恢复期间不能执行 guest 指令。之后由 O3 和 Ruby 执行前序，START 只划定统计起点。跨边界的在途事务仍由原组件负责接收、唤醒或清理。

[启动和运行配置](../../../../docs/simulation/gem5-runtime.md)由 CPU 工程维护。
