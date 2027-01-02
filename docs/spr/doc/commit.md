# 退休与恢复

一条较年轻的加法已经算完，较老的读还在等页表遍历。如果遍历最终报告缺页，程序必须能从出错的读恢复，不能留下那次加法的架构效果。这就是乱序核心还需要按程序顺序确认结果的原因。异常与重启规则见 [Intel SDM 卷三](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html)的中断与异常章节。

## ROB 为什么会堵住后端

重排序缓冲区（ROB）按程序序跟踪动态成员。执行后端可以先把结果交给依赖者，Commit 从队首检查必要效果、故障和顺序约束。队首还没准备好时，后面的普通指令即使已完成也不能越过它退休。积压最终会通过 ROB 空位传回 Rename。

同一条架构指令可能有多个功能成员。模型保留延迟提交和可重启的中间进度。例如 REP 的已完成迭代要在异常后仍可辨认。普通 Store 获得退休许可后，后续发布还由[写缓冲](store.md)承担。

默认的退休宽度限制本轮可以退休的槽数，完成通知还受[拍内顺序](timing.md#同一个-tick-中能看到什么)限制。如果通知在退休检查后才送达，即使本轮宽度有余量也要等下一次检查。

[Commit::nextService](../../../src/cpu/o3/commit.cc) 读取同一队首来决定何时再检查。已发出且仍等响应的读可以交给回调唤醒。已授予的普通计算至少要等到执行端下一次服务，较年轻的期限可以提前唤醒。队首可提交、发生异常、截断未完或有逐拍观察者时仍保留检查。能跳过的区间按原来的次数补计队首读取和零退休槽。

## 恢复有多个终点

分支实际解析不符时，Commit 根据程序序和预测版本选定需要保留的最后一条指令。通常保留分支本身。若读已经用错数据，访存顺序违规可能需要连这条读一起重做。更老的纠正可以取代较年轻的纠正。

执行恢复时，有三件事能部分并行。

- 前端按正确目标重新取字，可能命中已有的译码模板。
- 执行后端撤销年轻工作，向 Rename 确认已经处理到哪次截断。
- Rename 恢复寄存器映射，等待映射可见并重新取得整组资源。

下面是 Rename 的 `RecoveryTable`。同一线程的新截断会更新所需的确认序号，旧确认不能放行新路径。

```mermaid
stateDiagram-v2
    state "正常 Idle" as Idle
    state "等撤销确认 Waiting" as Waiting
    state "等映射可见 Restoring" as Restoring
    state "等正确组分配 Allocating" as Allocating
    Idle --> Waiting : 接受截断
    Waiting --> Waiting : 更新截断
    Waiting --> Restoring : 确认已覆盖本次截断
    Restoring --> Allocating : 映射已可见
    Allocating --> Idle : 首组获准分配
    Restoring --> Waiting : 新截断
    Allocating --> Waiting : 新截断
```

映射恢复期限从接受截断时就开始计算。若确认到达时期限已经过去，映射可以立即满足这一条件。即使确认和映射都已就绪，仍可能在等正确字节或 ROB 空位。首组分配、首次交付 IEW、首次获得执行端口还各有一段距离。用固定的错判罚时会掩盖这些差异。

## 撤销后还剩什么

尚未送到队列的预留可以撤回。已经启动的运算停止向错误路径交付结果，先前消耗的端口时间仍然过去了。已经被缓存接纳的读则要处理迟到回复，不能把数据写给复用该位置的新指令。前端改向、恢复映射、收完旧请求可以发生在不同时间。

## 中断何时可见

CLI、STI 对 IF 的更新在提交后生效。STI 将 IF 从 0 置 1 时，Commit 暂缓传播可屏蔽中断，直至下一条宏指令完成。内部重试保留这段保护，真正的异常入口结束保护。HLT 还需检查已挂起的中断，避免核在唤醒条件已满足后睡眠。详见 [Intel SDM 卷二 STI](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html) 和 [提交实现](../../../src/cpu/o3/commit.cc)。

## 有序指令的来源和执行

- **MFENCE 与 LFENCE。** 显式 MFENCE 先等[较老写完成](store.md#栅栏等到什么时候)，再开始 18 拍的自身服务。普通 LFENCE 默认有 6 拍局部等待。若 [Rename](../../../src/cpu/o3/rename.cc) 仍保留前一次 MFENCE 已退休的状态，LFENCE 可以省去这段等待。[Rename](../../../src/cpu/o3/rename.cc) 在接纳时将放开年轻指令分配的时点写入动态成员的 `renameRelease`。LFENCE 到达 ROB 队首开始服务，MFENCE 等到退休，各自在相应时点把序号回传。LFENCE 放开分配后，执行屏障仍能阻止年轻指令发射。
- **RDPMC。** [IQ](../../../src/cpu/o3/inst_queue.cc) 对连续读取按 10 拍接纳间隔限流，读结果延迟为 19 拍。后续选择器依赖前一次结果时，还须等到该结果可用。
- **RDTSC。** 可以越过较老的独立执行。组件前端下，[IQ](../../../src/cpu/o3/inst_queue.cc) 在发射时占用全核的采样通道 26 拍，读结果的最早完成延迟为 19 拍，另须完成 12 个内部整数动作。EAX、EDX 来自同一次采样。每线程可有一次采样提前于较老未退休指令，该次采样到达提交队首再过 9 拍才允许下一次读，同时仍须满足通道间隔。撤销时释放对应的在途状态，已经消耗的资源时间保留。
- **RDTSCP。** 在 ROB 头等待较老执行与读完成，25 拍内部服务和 15 个内部整数动作可以重叠，已退休写仍可能在写出。两种读都通过[内部整数动作](../../../src/cpu/o3/internal_alu_work.hh)取得共享整数端口，每次读每拍至多取得一个。这里的发射及完成时限是 SPR 短窗校准值。
- **PAUSE。** 首条的 33 拍服务最多与退休反馈前的流水阶段重叠 8 拍。连续的 PAUSE 可以复用启动过程，写缓冲仍能继续工作。
- **STD 和 CLD** 在第一条读取旧 DF 的成员处判定。方向改变时等到 ROB 队首，先排空，再由[序列器](../../../src/cpu/o3/serial_service.hh)占用执行资源。撤销的内部包占用分配带宽，未进入选择。写回原值沿用普通路径。串操作读取更新后的 DF。
- **REP MOVS 和 STOS** 在入口确定[服务类型](x86.md#串操作的选择与推进)。额外控制工作从当前可用的退休宽度扣除，末成员等到控制工作排完才能提交。外部可见的逐元素访问和重启依旧由 ISA 与 LSQ 处理。
- **SERIALIZE 与 CPUID。** 对同时标有 `isSquashAfter()` 和 `isSerializing()` 的操作，[前端](../../../src/cpu/o3/frontend_fetch.cc)暂停后续交付，[Commit](../../../src/cpu/o3/commit.cc)在队首等较老写排空，退休后从后继位置重新取指。这项规则覆盖 [SERIALIZE](../../../src/arch/x86/isa/decoder/system.isa)、[CPUID](../../../src/arch/x86/isa/formats/cpuid.isa) 和[满足条件的控制寄存器写](../../../src/arch/x86/isa/operands.isa)。模型未单独标定 CPUID 各叶和子叶的执行时间。

DIVSD 浮点辅助的两条已测路径各有六段交付，微小结果路径多两个槽。恢复会影响相邻指令的供给，尤其是 LFENCE。分组、取消的内部操作和端口选择来自可观察的差分，不足以还原真实微码内容及内部地址。

这些是模型对资源和顺序的具体表达。前端交付量、内部执行动作和退休槽数可以不同，无法从其中一项还原硬件微码。

**实现入口**　[Commit](../../../src/cpu/o3/commit.cc) · [ROB](../../../src/cpu/o3/rob.cc) · [恢复状态机](../../../src/cpu/o3/sml/recovery.hh) · [顺序指令](../../../src/cpu/o3/ordering.hh) · [配置](../config/parameters.md#访存写发布与顺序服务)

[整机总览](README.md) · [分支预测](branch.md) · [重命名](rename.md)
