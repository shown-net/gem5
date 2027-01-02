# KVM 与详细核接管

启动操作系统、装入程序和运行初始化代码，可能离要研究的指令还很远。模型让 KVM 借助宿主处理器执行这一段，到选定的交接点 HANDOFF 保存现场。恢复后由详细核继续执行。**接管的关键在于同一段程序能从正确的下一步继续，并且不在切换过程中多走一步。**

## 官方 v26 已有的能力

以 `fed0e07e93` 为基点。官方 gem5 已有 KVM 虚拟 CPU、宿主计时、线程上下文同步、排空（drain）和处理器切换。模型默认关闭 `usePerf` 和 `usePerfOverflow`，沿用上游按宿主单调时钟经过时间推进 KVM 的路径。KVM 这段执行用来建立系统现场，不能据此推算目标 O3 的指令延迟。

## 交接时保留哪些状态

| 要保持的一致性 | 当前实现 | 少了这一步会怎样 |
|---|---|---|
| 客体可见的处理器能力 | 板级配置采用 8457C KVM 与详细核共同能力。KVM 从同一 x86 ISA 展开 CPUID 表，包括客体拓扑、物理缓存容量、支持的扩展状态和 TSC 比率 | 客体可能在 KVM 阶段选中详细核无法继续执行的路径 |
| 客体时钟 | KVM 运行时维护 TSC，暂停时以共同时间基准保存各核读数。恢复执行的 CPU 从该时刻继续计时 | 各核时间可能错位，或将检查点离线期间算入客体时间 |
| 寄存器现场 | 交接时同步线程上下文，读写模型相关寄存器（MSR）时检查实际传输的条目数 | 局部传输成功也可能留下缺项 |
| 中断和设备访问 | 核对 HLT 与中断到达的竞争，等待挂起的本地 I/O 读完成。排空要等这些工作结束 | 保存时可能漏掉唤醒，或在读取结果尚未写入架构目的时复制现场 |

### 架构状态由谁交付

沿用 v26 的 [KVM 同步](../../../src/cpu/kvm/base.cc) 和 [x86 寄存器转换](../../../src/arch/x86/kvm/x86_cpu.cc)，由 `syncThreadContext()` 更新线程的架构现场。完成 HANDOFF 的 MMIO 或命中 START 断点后，在 KVM 内核对 PC、CR3 和通用寄存器。原始 KVM 结构仅供 KVM 内部使用，功能前序、序列化和切核均从 ThreadContext 读取架构状态。

模型保留 [RFLAGS](../../../src/arch/x86/utility.cc) 中 CF 和 OF 的独立读写。x87 按 TOP 映射栈槽，保留与 MMX 共用的低 64 位和高 16 位，同时提供浮点执行使用的转换值。原始位能传递并不保证详细核的所有浮点运算都以 80 位精度执行。页表根识别忽略 CR3 的低 12 位，寄存器同步仍核对完整 CR3。PCID、SMAP 等能力沿用现有 ISA 和客体配置。

### KVM 可以同步哪些 MSR

[KVM_GET_MSR_INDEX_LIST](https://docs.kernel.org/virt/kvm/api.html#kvm-get-msr-index-list-kvm-get-msr-feature-index-list) 在数组过小时返回 E2BIG，并给出所需项数。[KVM 接口](../../../src/cpu/kvm/vm.cc) 按返回数量重新分配，再读取完整列表。同一实例的各核通过 `call_once` 共享只读的支持列表。各 vCPU 的实际寄存器值仍分别读取。

### CPU 描述与拓扑

CPU 工程用 8457C 上的 `KVM_GET_SUPPORTED_CPUID` 结果和详细核能力选定共同特征位，在平台配置中统一维护。KVM 启动前用 [x86 ISA](../../../src/arch/x86/isa.cc) 的 [CPUID 查询](../../../src/arch/x86/cpuid.cc) 生成 `KVM_SET_CPUID2` 的输入。O3 和 Timing 使用同一描述，KVM 专有的半虚拟化服务不进入客体。更换宿主平台时应重新确定特征集合。

叶 01H、0BH 和 1FH 描述单封装、每核单线程的客体拓扑，包含 CPU0。02H 的描述符 0xff 引导运行库按 04H 子叶枚举私有 L1、L2 和共享 LLC。CPUID 与 Ruby 的 LLC 均为 97.5 MiB、15 路。15H 按模拟 APIC 总线频率和 TSC 倍率给出时钟换算。

### 从处理器能力到 Linux 实际选路

[guest_isa](../../../configs/spr/ruby_board.py)为 KVM 和详细核准备同一描述。宿主支持列表、给 vCPU 安装的表、客体执行 CPUID 的结果、Linux 判定的功能以及切核后的行为都要分开核对。尤其要注意依赖控制寄存器的动态位、叶 0DH 的状态大小和子叶。只在 KVM 时执行过的初始化代码，不能证明 O3 支持其选中的实现。

| 选择 | 会改变的工作 | 需要在详细核核对 |
|---|---|---|
| `cx16`，01H.ECX[13] | Linux 可在分配释放路径选用 16 字节比较交换 | [译码](../../../src/arch/x86/isa/decoder/memory.isa)共用宽度相关的 CMPXCHG8B 微码。核对成功、失败、ZF、两半回读、未对齐异常和跨核唯一成功者 |
| `3dnowprefetch`，80000001H.ECX[8] | 若显式指定，只替换该位。否则保留模型扩展叶。Linux 可在缺页与锁慢路径把 T0 提示替换为 PREFETCHW | [预取微操作](../../../src/arch/x86/isa/microops/ldstop.isa)为对应形式附加 PF_EXCLUSIVE。区分软件提示、请求接纳和 Ruby 实际取权。该位不控制硬件数据预取 |
| `smap`，07H.0.EBX[20] | 用户缓冲区访问序列和页权限 | 核对 CR4、AC、STAC/CLAC 和异常后恢复，见[系统指令](x86.md) |
| XSAVE、SMEP、PKU、LA57 | FPU 保存恢复、访问权限和页表格式 | [写 CR4](../../../src/arch/x86/isa/microops/regop.isa)的掩码仅允许低 11 位和受门控的 FSGSBASE、PCIDE、SMAP。不能只放开能力位 |

[KVM 状态同步](../../../src/arch/x86/kvm/x86_cpu.cc)的 XSave 接口用于传输 FPU 状态，现有转换覆盖传统 x87 和 XMM。使用该接口不能证明客体已启用 OSXSAVE，也不能证明 YMM 高半、ZMM、opmask、PKRU 或 tile 状态能完整通过交接。对于 SPEC_CTRL 等可保存的寄存器，还需另查 O3 后端是否实际消费相应位。PRED_CMD 为命令，重点是执行时发生的副作用。

### 暂停和恢复时的 TSC

KVM 运行时，普通寄存器同步不改写 TSC。所有事件队列暂停后，[排空路径](../../../src/arch/x86/kvm/x86_cpu.cc)用一次 TSC 读数减去对应核的 KVM 偏移，得到按客体频率计算的共同参考值。加回各 vCPU 的独立偏移，便可把同一时刻的各核 TSC 存入现有 ISA 寄存器，空闲核也参与。每核的 `TSC_AUX` 随普通 MSR 保存。若客体曾单独改写某核的偏移，核间差会保留。

冷启动或恢复到 KVM 时，一次性按当前参考值建立全体偏移，跳过检查点离线期间。切到详细核时，[ISA](../../../src/arch/x86/isa.cc) 复制架构 TSC 值，按当前模拟 tick 重新确定偏移。此后 TSC 与设备都以模拟时间为基准。

| 详细核读数 | 计算方式 |
|---|---|
| 架构 TSC | `offset + floor(curTick × tsc_frequency / tick_frequency)`，按 64 位无符号数读 |
| 核心周期跨度 | 同一固定时钟域上两次提交的 tick 差除以实际 `clock_period`。核停顿和休眠时，经过周期与活动周期可能不同 |
| LAPIC 单次期限 | 装载初值时的总线时钟边沿加上 `初值 × 分频系数 × 总线时钟周期` |

TSC 频率用整数 Hz，核心和设备的周期取整数 tick。即使核心和 TSC 的标称频率相同，也要按各自表示换算。核对 TSC 增量时，两端分别取整后再相减。

### 运行中怎样核对时间和唤醒

客体 TSC 在两次排空之间按宿主参考时钟走。设备时间由事件队列推进。
普通 [KVM 运行](../../../src/cpu/kvm/base.cc)统计进入内核前后经过的单调时钟时间。
量子同步、线程等待和模拟器处理设备访问也会消耗宿主时间。
跨核 TSC 在检查点对齐，仍可能看到 TSC 增量和设备时间增量不同。
两者之比随前缀和调度变化，不能用固定倍率校正。

- 只有按下一事件期限启动过计时器的 KVM 运行，才能在计时到期时直接等到该事件。
  `kvmRun(0)` 完成挂起 I/O 后返回一个 CPU 周期，另计合并 MMIO 的处理时间。不能沿用上次退出时的定时器状态。
- [本地 APIC](../../../src/arch/x86/interrupts.cc) 的定时器初值写零会取消已安排的到期事件。
  非零写入从下个总线时钟边沿重新计数，起始边沿之前读回初值。
  32 位初值先扩展到 64 位再乘分频系数，长周期不会被截断。
  单次和周期模式的架构语义见 Intel SDM 卷 3A §13.5.4，分支覆盖需另查运行证据。
- 比较同一启动代次的 RuntimeReady 和 HANDOFF。各取活动 `startN.core.isa` 中的 TSC 偏移和 `root.globals.curTick`，分别计算每核 TSC 时间增量和事件队列时间增量。按每个检查点的实际 vCPU 数报告核间差。
- 每核只查看一份 `startN.core.interrupts`。仅当 `apicTimerEventScheduled` 为真时才将 `apicTimerEventTick` 与交接、START、END 及 COMPLETE 的 tick 比较。若交接时保存的期限已晚于待查区间，继续检查已挂中断、后续重编程、屏蔽位及 HLT 状态。交接读数本身无法证明是否实际递送过中断。

固定工作量 ROI 只计详细核的 [Marker 提交区间](roi.md)。若流程跨交接比较时钟或受超时、睡眠、唤醒影响，结合 [Linux 服务记录](../config/observation.md#linux-系统服务)判断前缀留下的状态是否改变了被测路径。

## 多核怎样停在交接点

[板级配置](../../../configs/spr/runtime_board.py)在多核启动和准备现场时把主事件队列与客体 CPU0 的队列放在同一宿主核上，其余 vCPU 各用一核。[模拟线程](../../../src/sim/simulate.cc)按 `eventq_cpus` 绑定并核对亲和性。详细恢复在队列 0 上切核，不再让 KVM 前进。

并行 KVM 中，发起交接的 vCPU 执行 hypercall 后，模拟器可能到下一个全局同步点才退出。若让它继续运行，紧随其后的开始标记就可能被 KVM 越过。

模型在 HANDOFF 的 hypercall 4 处将发起线程的 ContextID 和地址空间记入 System。并行 KVM 先发起暂停，再通过 `kvmRun(0)` 让内核完成 MMIO 读并写回目的寄存器。取得真实的下一条指令地址后，发起线程进入 Halted，等待恢复逻辑显式激活。其他核到达各自的安全停点，系统完成排空后保存[检查点](checkpoint.md)。

```mermaid
sequenceDiagram
    participant G as 客体发起线程
    participant K as KVM 与交接处理
    participant B as SPR 板级脚本
    participant O as 详细核
    G->>K: HANDOFF
    K->>K: 记录身份，完成通信读，暂停发起者
    K->>B: 到达安全退出点
    B->>B: 保存检查点
    B->>B: 新进程在队列 0 恢复现场
    B->>O: 切核并配置观测
    O->>O: 激活相同上下文并执行前序
```

## 恢复后谁先运行

[KernelSession.restore_handoff](../../../configs/spr/fs_x86_guest.py) 在事件队列 0 恢复检查点。Marker 用 System 保存的 ContextID 在 `system->threads` 中查找暂停线程。[BaseCPU::takeOverFrom](../../../src/cpu/base.cc) 把相同编号重新绑定到详细核的 ThreadContext。Marker 再次按编号查找，核对参与核与页表根，完成观测配置后唤醒发起者并清除交接编号。整个过程在首次推进客体之前完成。

默认工作核使用 O3，CPU0 用 Timing 核承担系统管理。需要独立协调者的 copies 模式给 CPU0 使用 O3。[板级装配](../../../configs/spr/ruby_board.py)根据运行参数选择核型和切换顺序。默认从 HANDOFF 开始详细执行，形成缓存、翻译和预测历史。单工作核进程内交接也可选择 [START 冷接管](checkpoint.md#start-冷接管)。两者共用 [ROI 端点](roi.md)。

**gem5 实现**　[KVM 排空与唤醒](../../../src/cpu/kvm/base.cc) · [x86 状态同步](../../../src/arch/x86/kvm/x86_cpu.cc) · [交接入口](../../../src/sim/pseudo_inst.cc) · [发起者与恢复](../../../src/cpu/o3/probe/calibration_marker.cc) · [通用切核](../../../src/python/m5/simulate.py)

**gem5 板级入口**　`configs/spr/` 下的 `ruby_board.py`、`runtime_board.py` 和 `fs_x86_guest.py`。

[整机总览](README.md) · [检查点与恢复](checkpoint.md) · [ROI 与观测边界](roi.md)
