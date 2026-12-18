# KVM 与详细核接管

启动操作系统、装入程序和运行初始化代码，可能离要研究的指令还很远。dev 让 KVM 借助宿主处理器执行这一段，到选定的交接点 HANDOFF 保存现场。恢复后由详细核继续执行。**接管的关键在于同一段程序能从正确的下一步继续，并且不在切换过程中多走一步。**

## 官方 v26 已有的能力

以 `fed0e07e93` 为基点。官方 gem5 已有 KVM 虚拟 CPU、宿主计时、线程上下文同步、排空（drain）和处理器切换。dev 默认关闭 `usePerf` 和 `usePerfOverflow`，沿用上游按宿主单调时钟经过时间推进 KVM 的路径。KVM 这段执行用来建立系统现场，不能据此推算目标 O3 的指令延迟。

## dev 对交接做了什么

| 要保持的一致性 | 当前实现 | 少了这一步会怎样 |
|---|---|---|
| 客体可见的处理器能力 | 以宿主 KVM 支持表为基础，结合详细核的 CPUID 特征与可保存的扩展状态，按板级拓扑填写相关条目 | 客体可能在 KVM 阶段选中详细核无法继续执行的路径 |
| 客体时钟 | 按配置设置并核对虚拟时间戳计数器（TSC）频率，同时处理 CPUID 中的频率描述 | 两个阶段可能对同一时间戳增量采用不同换算 |
| 寄存器现场 | 交接时同步线程上下文，读写模型相关寄存器（MSR）时检查实际传输的条目数 | 局部传输成功也可能留下缺项 |
| 中断和设备访问 | 核对 HLT 与中断到达的竞争，等待挂起的本地 I/O 读完成。排空要等这些工作结束 | 保存时可能漏掉唤醒，或在读取结果尚未写入架构目的时复制现场 |

这些检查覆盖的是当前 x86 客体和接管路径。可用特征仍受宿主 KVM 和详细核实现约束。TSC 频率、KVM 的宿主计时和 O3 的核心时钟有不同用途。

## 多核怎样停在交接点

并行 KVM 中，发起交接的 vCPU 执行 hypercall 后，模拟器可能到下一个全局同步点才退出。若让它继续运行，紧随其后的开始标记就可能被 KVM 越过。

dev 在 HANDOFF 的 hypercall 4 处记录发起者的地址空间。在存在并行同步间隔时，将发起线程置为 Halted，交由恢复逻辑显式激活。其他核到达安全停点，系统完成排空后保存[检查点](checkpoint.md)。这并不要求所有线程在同一条程序指令上停止。

```mermaid
sequenceDiagram
    participant G as 客体发起线程
    participant K as KVM 与交接处理
    participant B as CPU 工程的板级脚本
    participant O as 详细核
    G->>K: HANDOFF
    K->>K: 记录身份并暂停发起者
    K->>B: 到达安全退出点
    B->>B: 保存检查点
    B->>B: 新进程在队列 0 恢复并核对现场
    B->>O: 切核并配置观测
    O->>O: 激活相同上下文并执行前序
```

## 恢复后谁先运行

CPU 工程的 `KernelSession.restore_handoff` 把恢复对象放在事件队列 0，核对保存的 Tick、发起者、地址空间、排空和启动状态。在首次推进客体之前执行切核，切换后再次确认 Tick 没有前进。配置好观测后，按原上下文编号激活新处理器中的线程。

默认工作核使用 O3，CPU0 用 Timing 核承担系统管理。需要独立协调者的 copies 模式给 CPU0 使用 O3。核型、板级接线和切换顺序由 CPU 工程选择。模型的缓存、翻译和预测状态还需依靠 HANDOFF 之后的详细执行建立，见 [ROI](roi.md)。

**gem5 实现**　[KVM 排空与唤醒](../../../src/cpu/kvm/base.cc) · [x86 状态同步](../../../src/arch/x86/kvm/x86_cpu.cc) · [交接入口](../../../src/sim/pseudo_inst.cc) · [发起者与恢复](../../../src/cpu/o3/probe/calibration_marker.cc) · [通用切核](../../../src/python/m5/simulate.py)

**CPU 工程入口**　`src/collection/gem5/` 下的 `models/ruby_board.py`、`sim/runtime_board.py` 和 `sim/fs_x86_guest.py`。

[整机总览](README.md) · [检查点与恢复](checkpoint.md) · [ROI 与观测边界](roi.md)
