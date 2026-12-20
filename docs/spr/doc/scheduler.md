# 调度与发射

两条就绪的指令能不能同时发射？先看它们能用哪些端口，再看谁先选。**端口总数相同，允许哪些动作共用端口以及如何解决冲突，都会改变吞吐。** [《优化手册》表 2-3、2-4](README.md#设计依据与边界)给出了 Golden Cove 的执行资源分工，具体的仲裁策略由模型定义。

## 从派发到选中

重命名完成后，执行后端（IEW）接收指令，将需要调度的工作放入指令队列（IQ）。队列跟踪物理输入版本、生产者和可用的执行服务。共享队列有总容量，向量、需求读和写数据还有各自的上限。总项有余量时，某一类仍可能先占满。

通常要同时满足三件事。指令已在队列中等待足够长，所需操作数已经就绪或符合提前选择条件，本轮仍有发射额度和适用的执行资源。调度器每拍选择一次，按年龄比较当前可见的候选。一个端口忙时，使用其他端口的年轻指令仍有机会前进。

举一个只考虑两个端口的例子。老动作 A 可用 p0 或 p1，年轻动作 B 只能用 p0。两个端口开拍都空闲。

| A 按轮转顺序选到 | B 的结果 | 当拍发射 |
|---|---|---|
| p0 | 等下一轮，p1 空闲 | 只有 A |
| p1 | 可以用 p0 | A 和 B |

整数端口选择在实际授予后才推进轮转位置。模型不会为了多发一个动作而把已经授予的 A 挪到另一端口。这项选择会改变争用，不能从公开的端口列表直接推导出来。

## 哪些等待者共享容量

[IQ](../../../src/cpu/o3/inst_queue.cc) 检查总量和指令实际需要的各类名额。整数与向量算术竞争共同的算术名额，向量运算仍受向量容量约束。纯访存、分支和单独的写地址、写数据动作不占算术名额。拆开的写地址和写数据各自等待各自的源，分开发射和释放。各类上限来自阻塞前驱的容量对照，不能直接相加推断物理槽数。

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

这条预测路径只覆盖合格的整数消费者。访存、控制转移、融合成员和整数除法等另走各自的调度规则。需求读自身也会在发射后继续占用 IQ 项，保留处理重放的能力。

**实现入口**　[IEW 派发](../../../src/cpu/o3/iew.cc) · [IQ 选择与提前唤醒](../../../src/cpu/o3/inst_queue.cc) · [OperandProgress](../../../src/cpu/o3/sml/operand_progress.hh) · [端口仲裁](../../../src/cpu/o3/int_execution.cc) · [宽度与连接](../config/parameters.md#宽度和阶段连接)

[整机总览](README.md) · [执行与结果转发](execution.md) · [Load 单元](load.md)
