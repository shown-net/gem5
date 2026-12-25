# SPR dev 配置

[SPR 入口](../README.md) · [按组件读时序](../doc/README.md)

| 要复核的内容 | 正式数值或清单 | 读法 |
|---|---|---|
| 时钟、流水线、容量、端口、翻译、缓存、互连和 DRAM | [microarchitecture.yaml](../../../configs/spr/microarchitecture.yaml) | [字段、单位、作用点和约束](parameters.md) |
| 执行服务、指令族和 XED 形式覆盖 | [instructions.yaml](../../../configs/spr/instructions.yaml) | [动作绑定、优先级和特例](instructions.md) |
| 模型事件路径、单位和含义 | [events.yaml](../../../configs/spr/events.yaml) | [实例路径和端点值](events.md) · [模型观测与资源收支](observation.md) |

[板级脚本](../../../configs/spr/ruby_board.py)把前两张表组装成模型，第三张表交给[统计选择器](../../../configs/spr/stat_paths.py)。通用 O3 单独实例化时不会自动读取这些表。

## 默认值与生效值

[运行入口](../../../configs/spr/fs_x86_guest.py)接收平台条件、三表目录和时序差异。[模型解析](../../../configs/spr/model.py)从平台写入 `system.sys_clock`、`system.uncore_clock`、`isa.tsc_frequency`、`cache.l3_assoc` 和 `cache.l3_size`。这五项由 CPU 的公共环境及容量计算给出，模型候选不能覆盖这些输入。

按名称递归合并映射，列表整体替换。数字索引和操作数字节宽度要归一到相同的键。扫描只能修改已声明的时序叶子，保持值类型。`system`、`isa`、`kvm`、LLC 路数、容量与 bank 数均不能用模型点覆盖。LLC 容量从路数统一派生，不能只改每个 bank 的大小。缓存行大小、TSC 等启动时已经可见的条件要与恢复状态一致。

## 板级装配

[gem5.components.spr](../../../src/python/gem5/components/spr.py) 接收已解析的参数。
[本仓板级脚本](../../../configs/spr/ruby_board.py)提供 `configure_cores(cores, values, isa_values)` 的核包装器和有效 ISA，
用 `make_cache(values)` 和 `ruby_memory(params, values["memory"])` 构造层次。
`params` 含系统参数和本次的 `mem_size`。

1. 按 [X86O3CPU](../../../src/arch/x86/X86CPU.py) 建详细核，向各原生对象写入 `o3` 子树。单线程、解耦取指、组件前端、分支预测器类型和整数端口连接由实现给定。板级为 dev 额外置 `branchPred.installRasSites = True`。按最终 ROB 与分配信用派生物理存储。只改通用类默认值不能覆盖已显式给定的参数。
2. 将 `execution.services`、`families` 和 `instructions` 交给 [resolve](../../../src/arch/x86/spr_instructions.py)。将返回的服务建成 `InstructionService` 写入每核 `executionFUPool.instructionServices`。收齐本板全部 O3 核的 SimObject 后，调用一次 `spr_instructions.install(detailed, actions)`。各译码器共享只读的[动作规则](instructions.md#从形式读到动作)，执行资源仍由各核独立持有。
3. 非 KVM 核分别建 [X86MMU](../../../src/arch/x86/X86MMU.py)。核内 ITB、DTB 设 `split_l1`，各自指向同一个 `entry_type="unified"`、`shared_domains=True` 的 STLB。两个 Walker 指向该核同一个 `X86PagingStructureCache`，再写入 `mmu`。共享范围止于核内。
4. 取出 `cache.geometry`，将 LLC 总容量除以 bank 数，连同其余缓存字段、uncore 时钟和 `network` 交给 [MESIF 三级层次](../../../src/python/gem5/components/cachehierarchies/ruby/mesif_three_level_cache_hierarchy.py)。由 [DDR5 子通道](../../../src/python/gem5/components/memory/ddr5_subchannel_memory.py) 建内存端口，逐个应用 `memory.mem_ctrl` 及所含的 `dram`。
5. 核数、工作核身份、RAM 总量、guest ISA 特征、地址空间和初态由板级给出。全系统路径在 KVM 交接后切换，工作核使用 O3。CPU0 由 `system.housekeeping_o3` 选择，copies 强制使用 O3。START 前的访存和预测会改变窗口初态，见[观测边界](../doc/roi.md)。

## 怎样复核一次选择

以依赖乘法为例，先用 [x86 绑定](../doc/x86.md) 识别动作及操作数宽度，再用服务和覆盖确定可用端口、间隔及输出延迟。按 [Load 单元](../doc/load.md) 找到实际接纳时点，用[调度与发射](../doc/scheduler.md)判断读点，从[执行与转发](../doc/execution.md)确定结果何时可用，最后核对[授予、启动、发布与退休](observation.md)。把服务延迟直接加到取指拍会遗漏入队、依赖和资源竞争。

检查已构造实例时，先看同次 `config.ini`（CPU 发布为 `config.ini.gz`） 中详细核、译码器、服务、缓存和时钟对象的字段。统计分组与参数路径不必相同。例如执行子组挂在 `core.iew` 下，`core.lsq` 是共享资源，`core.lsq0` 属于线程 0。选择统计只影响记录内容。
