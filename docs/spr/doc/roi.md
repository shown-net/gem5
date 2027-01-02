# ROI 与观测边界

ROI 是希望单独观察的一段程序执行。一个循环希望从第二次迭代开始计量，第一次迭代又需要建立缓存和分支历史。模型可以在第一次迭代之前切入详细执行，到第二次迭代才取起始快照。**详细执行从哪里开始，统计从哪里开始，是两个独立的选择。**

## 从交接到结束

官方 v26（`fed0e07e93`）提供工作项开始与结束、检查点、统计操作和 hypercall 退出机制。模型新增 x86 Marker 识别和按处理器、按任务取快照的逻辑。CPU 工程选择插桩位置、参与者和观测项目，把标记地址交给模型。

[CalibrationMarker](../../../src/cpu/o3/probe/CalibrationMarker.py) 直接注册 Commit 和可选的内核、填充监听器。
板级将该对象挂在每个需要识别标记的核上，HANDOFF 仍按上下文 ID 交接。
[退休校验](../../../src/cpu/o3/probe/calibration_marker.cc)检查地址空间、指令和阶段，在 Commit 时采集统计。
各核 END 结算统计，COMPLETE 确认参与者均已结束并终止任务。

[独立 FTC 采集](../../../src/ftc/README.md)在 NonCaching 核上执行相同标记。共同 ROI 始于首个 START 完成后，止于最后一个 END 完成时。完整软件宏按末成员归属，访存按实际请求成员归属。
两次执行可共享 HANDOFF，分别核验参与者和工作量。

```mermaid
flowchart TD
    H[HANDOFF 保存交接现场] --> R[恢复并切入详细核]
    R --> W[执行前序]
    W --> S[START 起始快照]
    S --> B[目标程序段]
    B --> E[END 结束快照]
    E --> C[COMPLETE 确认任务结束]
```

| 边界 | 模型看到的事件 | 作用 |
|---|---|---|
| HANDOFF | KVM 阶段的交接 hypercall | 记录发起者和地址空间，建立可恢复的现场 |
| START | 指定地址的用户态 SERIALIZE 退休 | 直接保存起始统计与 tick |
| END | 指定地址的用户态 LFENCE 退休 | 直接保存结束统计与 tick |
| COMPLETE | 合格协调者在指定地址退休架构 NOP | 确认所有必要的 END 已到，结束任务 |

多成员指令只在最后一个成员退休时检查。模型还要匹配程序计数器、当前特权级、页表根和端点顺序。一次错误路径的取指即使经过标记地址，也不会开始计量。[统计实现](../../../src/sim/calibration_stats.cc)在同一次 Commit 回调中直接采样。每核状态依次为 AwaitStart、Measuring、Ended，重复或逆序的有效端点报错。业务程序内其他位置的读表和排序指令仍走通用 ISA 实现。

入口 SERIALIZE 等待较老写排出，前端暂停交付后续指令，退休后重新取指。模型无需读表，入口不再执行额外的 LFENCE。出口 LFENCE 约束本地执行，允许缓冲写入在 END 后继续排出。退休计数包含出口 LFENCE，入口及出口 SERIALIZE 均在统计窗外。

### 在 execve 前交接

启动器可以在进入目标 ELF 前交接。仅在配置了目标 ELF 的确认地址时，[标记探针](../../../src/cpu/o3/probe/calibration_marker.cc) 允许协调核在首次 START 前用该用户态标记确认新的页表根。之后仍按每核地址空间检查 START 和 END。程序加载、建立映射和创建副本属于详细执行前序，不计入业务时间。

## 多核窗口怎样组合

- **Team。** 工作线程共享交接地址空间，各参与核分别执行自己的 START 和 END。交接可以由合格的工作核发起。协调者在自己的 END 之后，待所有参与核结束再执行 COMPLETE。
- **copies。** CPU0 负责交接和最终确认。各副本使用与协调者不同的地址空间，每个工作核在 START 时确定自己的页表根，END 必须与其匹配。
- **协调核窗口。** 手写多核程序可以仅由协调核提交端点。辅助核继续产生流量，不为其创建 Marker 或私有统计窗口。

通常，核内和私有缓存统计跟随所属工作核。LLC、互连和内存控制器使用任务窗口，从最早的 START 到最后的 END，只取一次。

例如 A 先开始也先结束，B 在 A 结束前开始，稍后才结束。A 的 END 之后若有一份旧请求的应答经过互连，这次传输仍可能进入任务窗，A 的本核观测已结束。把每核窗口相加会重复计算重叠区间。COMPLETE 不能把已经封闭的窗口延长。

## 跨过窗口的工作怎样处理

默认路径在 START 保留详细前序形成的缓存、TLB 和预测历史。[START 冷接管](checkpoint.md#start-冷接管)在入口 SERIALIZE 执行前切核，跳过 O3 详细前序。两条路径都在入口 SERIALIZE 退休时采样。窗内退休的写可以到 END 之后才收到发布应答，END 不要求整机先排空。

因此，解释一项读数需要知道它记录的是发射、接纳、完成还是退休。具体计数定义见[模型观测](../config/observation.md)，选择与读数方式见[事件配置](../config/events.md)。

**gem5 实现**　[交接 hypercall](../../../src/sim/pseudo_inst.cc) · [Marker 退休识别](../../../src/cpu/o3/probe/calibration_marker.cc) · [观测范围与快照](../../../src/sim/calibration_stats.cc)

**gem5 板级入口**　`configs/spr/marker.py` 配置标记，`configs/spr/fs_x86_guest.py` 注册参与者并处理任务退出。

[整机总览](README.md) · [KVM 与详细核接管](kvm.md) · [检查点与恢复](checkpoint.md)
