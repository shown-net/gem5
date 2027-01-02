# Sapphire Rapids 时序模型与配置

[版本日志](CHANGELOG.md) · [开发与发布](../gem5-workflow.md)

当前参考版为 [`spr/v1.3.0`](CHANGELOG.md#130--分配发射与访存恢复)，基于 gem5 v26.0.0.0。适用范围为 x86 全系统、每核一个硬件线程、Ruby MESIF 三级缓存。构建与检查见[复核参考版本](../gem5-workflow.md#复核参考版本)。复用旧配置时先核对[参数变化](CHANGELOG.md#复用旧实验配置)。

从[整机总览](doc/README.md)看一条读指令怎样影响后续乘法和退休。查某个部件时，可以直接用[组件目录](doc/README.md#按组件查阅)。[整机结构图源](doc/figures/spr-golden-cove-8457c.drawio)标出默认结构、连接与容量。

| 要了解的内容 | 阅读入口 |
|---|---|
| 动态指令、执行动作、资源和周期怎样关联 | [核心怎样算出周期](doc/README.md#核心怎样算出周期) · [怎样确认一次全系统结果](doc/README.md#怎样确认一次全系统结果) |
| 全局时间、同拍顺序、请求重试和核心唤醒 | [模拟时间与状态推进](doc/timing.md) |
| 一条 x86 指令怎样产生依赖、资源需求和结果 | [指令表示](doc/x86.md) · [执行服务与指令配置](config/instructions.md) |
| 从全系统启动到详细执行和观测 | [KVM 交接](doc/kvm.md) · [检查点与恢复](doc/checkpoint.md) · [ROI 与观测边界](doc/roi.md) |
| 默认值、板级装配与参数作用点 | [配置入口](config/README.md) · [结构参数](config/parameters.md) |
| 每项统计从哪里取、何时计数 | [选择器与读数](config/events.md) · [模型观测与统计口径](config/observation.md) |

## 规则与参数的边界

- [x86 静态语义](../../src/arch/x86/spr_semantics.hh)负责归类。先用指令族、操作数角色和宽度说明差异，只有已知例外才按具体编码收窄。O3 执行和退休观测读取同一份事实。
- [执行服务](config/instructions.md)定义动作、端口、延迟和接纳间隔。[结构参数](config/parameters.md)定义队列、层级和时序资源。[事件映射](config/events.md)给出计数来源。单次实验可以用 CPU 工程的 `--model` 覆盖已有时序参数。
- 核内每拍只选择一次。输入到达、选中、取得资源、结果可见和退休各有自己的条件。检查计数时同时说明它对应哪一步。

## 改一条时序规则时从哪里开始

先选出会因为这条规则而改变的**第一项决定**。例如读结果晚到会改变哪个候选有资格，写数据准备变慢会改变何时能向同址的读供数，内存应答被拒绝会改变谁仍占有返回位置。把规则放在有权作这一决定的对象上。全局事件队列只预约观察机会。

| 要改变的决定 | 源码入口 | 最先检查 |
|---|---|---|
| 读结果赶上本拍哪一步 | [核边沿](../../src/cpu/o3/core_edge.hh) · [结果发布](../../src/cpu/o3/iew.cc) · [LSQ 路径](../../src/cpu/o3/lsq_unit.cc) | 到达、真实唤醒、读提示获授与失约，同一完成只能通知退休一次 |
| 哪项能参与选择，端口何时确定 | [端口绑定](../../src/cpu/o3/port_binding.hh) · [IQ](../../src/cpu/o3/inst_queue.cc) · [执行资源](../../src/cpu/o3/fu_pool.cc) | 分开看预留、端口授予、真正启动和实际产值 |
| 同一行上哪些工作共用一个位置 | [共享端协议](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm) · [缺失记录](../../src/mem/ruby/structures/CacheMemory.cc) | 新分配、已经供数、确认、释放和仍需观察的事务 |
| 何时再争用网络出口 | [两级选择](../../src/mem/ruby/network/garnet/SwitchAllocator.cc) · [等待与唤醒](../../src/mem/ruby/network/garnet/Router.cc) | 保留真实获授者与在途信用，单独统计受阻轮数 |
| 多个目录能否一起发命令 | [命令选择](../../src/mem/ruby/slicc_interface/command_order.hh) · [实际移交](../../src/mem/ruby/slicc_interface/AbstractController.cc) | 成功才改变轮转位置。拒收后谁来通知下一次尝试 |
| 内存侧哪个阶段限制并行度 | [按突发和包分别记账](../../src/mem/read_credits.hh) · [IMC](../../src/mem/mem_ctrl.cc) · [DRAM](../../src/mem/dram_interface.cc) | 区分接纳、准备行、实际读命令、数据可用和下游接收 |

[结构参数](config/parameters.md)与[执行动作](config/instructions.md)决定硬件模型。推进方式的等价要求包括各核可见时刻、共享资源决定及窗口两端读数。独立动作可换序。端点相同仍不能判定所有同拍冲突。

## 版本与范围

[开发与发布](../gem5-workflow.md)说明模型版本与构建边界。[板级入口](../../configs/spr/fs_x86_guest.py)将外部传入的处理器、内存、时钟和窗口条件与本仓三表一起装配。CPU 工程负责构建、准备初态、选择观测和发布结果。复查时使用该次二进制与实际配置，部件文档的时间例子只用于推演机制。
