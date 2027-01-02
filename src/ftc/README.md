# x86 FTC 功能指令流

FTC 保存一次全系统执行中各工作核成功完成的成员，以及解释这些成员所需的编码、寄存器、请求、翻译、异常和调度事实。默认读取统一 ROI。中间层可以离线提取特征，在线使用时只能读取决策前已发生的事实。

## 采集和读取

使用 CPU 仓的 `python -B -m src.cli ftc "$exp"`。每个运行点发布一份 `capture.ftc`。容器使用 FTC v2 分块封装，内部 `metadata/contract.json` 指定 `ftc-atomic-2`、`fst-v8`、x86-64、生产策略摘要和调度版本。消费端需同时核对内部契约和记录版本。旧 FST v7 读取器无法直接读取本版。独立的 `capture.json` 和 `config.ini` 保存运行条件、验收信息、宿主耗时与配置。

读取需要 NumPy 和 `libzstd.so.1`。把本目录加入 Python 模块搜索路径。下面按块读取流 0 的共同测量段，输出每块首条记录的位置、PC 和声明的源槽、目的槽。调用者负责关闭容器文件。

```python
from atomic_ftc import Capture

with open("capture.ftc", "rb") as file:
    trace = Capture(file)
    layouts = trace.layouts(0)
    for first, rows in trace.records(0):
        row = rows[0]
        operands = layouts[int(row["layout"])]
        print(first, hex(int(row["pc"])), operands.sources, operands.destinations)
```

[读取器](atomic_ftc.py)的 `records(core, roi=False)` 返回从 HANDOFF 开始的全流。返回的 `first` 始终是核内绝对序号。直接读表用 `trace.open("tao_trace/cpu0.fst.requests")` 等文件接口，偏移按解压后的字节计算。读取时核对块摘要。表头、固定行和字典前缀的 Python 定义集中在同一模块。

## 独立功能板

[板级入口](../../configs/spr/ftc.py)沿用客体、ISA、KVM RuntimeReady 和 HANDOFF。恢复后在首个客体 tick 前切换到 `X86NonCachingSimpleCPU`。管理核 CPU0 和 1 至 4 个工作核共用事件队列 0。执行宽度为 1，关闭指令和数据时延停顿。执行频率取当前运行点，客体时钟仍会影响超时、轮询、中断和调度。

- 内存模式为 `atomic_noncaching`。连续 RAM 区间各用一份 SimpleMemory，通过 NoCache 总线保留 APIC、MMIO、DMA 和磁盘设备。恢复执行不装配 Ruby、MESIF、Garnet 或 DDR5 时序控制器。
- [NonCaching](../cpu/simple/noncaching.cc)取得有效的 MemBackdoor 后可直接取指。数据操作沿用 [Atomic 请求](../cpu/simple/atomic.cc)。[观察器](../cpu/simple/atomic_observer.hh)在请求被复用前记录实际分片。
- x86 MMU 负责权限、页表和翻译。部分 REP 指令按当前驻留翻译选择批量展开。功能板固定该判断使用的翻译表几何，独立于 O3 的时延、走表服务和预取参数。容器不记录翻译命中、缓存命中、预测结果、资源分配、执行延迟、周期或 PMU。

## 统一 ROI

`metadata/source-topology.json` 把流号 0 至 N−1 映射到工作 CPU 1 至 N。CPU0 管理客体，在独立副本模式下处理 EXEC 与 COMPLETE。每个工作核的流包含用户、内核及其他任务。各核都要核验本地 START、END，所有核在最后一个 END 完成时停写，客体继续完成业务校验并到达 COMPLETE。

`metadata/roi.json` 中的 `streams` 按核保存以下位置。序号从零开始，区间右端不含在内。

| 字段 | 含义 |
|---|---|
| `entry_records` | 首个有效 START 执行前，此核已经成功完成的成员数 |
| `roi_begin_record` | 首个 START 的 SERIALIZE 完成时，此核的下一条序号 |
| `records` | 最后一个 END 的 LFENCE 完成时，此核的下一条序号，也是保存总条数 |
| `start_begin_record`、`start_anchor_ordinal`、`end_anchor_ordinal` | 本核 START 宏起点、START 末成员和 END 末成员，另附两处 PC |

统一 ROI 为每核的 `[roi_begin_record, records)`。最早的 START 属于前序，晚到的 START 可以落在 ROI 内。先到 END 的核继续记录。切点可以落在其他核的宏指令内部。完整软件宏按末成员归属，访存按实际发出请求的成员归属。分析入口历史时，仅读取 `[0, entry_records)`，不能把后续完成情况提前算入。

跨表用 `(core_id, ordinal)` 定位。序号包含微操作和硬件入口，不能直接当作退休宏指令数或跨核全序。`tao_trace/manifest.txt` 每行依次为流号、`binary-roi`、主成员名、核号、前序和 ROI 的完整软件宏数、前序和 ROI 的成功成员数。

## 主记录和伴随表

每核主成员名为 `tao_trace/cpuN.fst`，下表列出附加后缀。字段均为小端。[主记录](fst_span.hh)从偏移 `HEADER.size + HOT.itemsize * ordinal` 读取。头为 72 字节 `<8sIIII6Q`，主记录为 40 字节 `<3Q2I2HhH`。

| 字段 | 字节 | 解释 |
|---|---:|---|
| `pc`、`address`、`next_pc` | 8 各 | 指令 PC、数据首片物理地址、控制流实际后继 |
| `token`、`layout` | 4 各 | 非零地址令牌和从零开始的本核槽位字典编号 |
| `size`、`flags`、`op`、`reserved` | 2 各 | 数据长度、功能标志、有符号操作类和零保留字段 |

[写入器](fst_capture.cc)用 `wireOp` 固定操作类编号。用户态 `op` 非负，内核操作类用 `-op - 2` 还原。仅在 `Branch` 与 `Outcome` 有效时读取 `next_pc`，实际方向看 `Taken`。主记录尾部有系统调用时，头中的偏移、个数和宽度定位 `<16Q` 行。首四项是成功成员序号、调用序号、保留线程字段和调用号。任务归属查线程计划。

| 后缀 | 内容 |
|---|---|
| `.code`、`.spans` | 译码上下文、机器码和动态宏跨度 |
| `.layouts` | 声明的源槽和目的槽、微 PC、存储角色和清零语义 |
| `.requests` | 请求角色、原始标志、字节掩码和分片属性 |
| `.vmap`、`.asmap` | 4 KiB 虚实页令牌和执行地址空间根的变化 |
| `.xlat`、`.ifetch` | 数据和取指翻译、页大小、翻译来源和可证的页表路径 |
| `.fsem` | 接受的异常与中断、成功执行的硬件入口和放弃前缀标志 |

`.code`、`.spans`、`.layouts`、`.requests`、`.ifetch` 共用 48 字节表头 `<8s4I3Q`，依次是标识、版本、头长、核号、行前缀宽度、成功成员数、表项数和主记录流摘要。

### 编码和宏跨度

`.spans` 每行 `<QII` 给出独占结束序号、编码下标和标志。首段从零开始，下一段从前段终点开始。标志值 1、2、4、8、32 分别表示观察到起始成员、完整、硬件入口、微码、末成员之前存在控制操作。`(flags & 7) == 3` 表示完整软件宏。故障前成功的成员和关窗时尚未完成的末段都保留。

`.code` 行为 `<QB15s`，依次为译码上下文、长度和机器码。硬件入口长度为零，上下文位置存入口微 PC。相同 PC 可以对应不同编码，相同编码可以有不同的展开。

### 槽位和写者

`.layouts` 的 `<I4B` 前缀为微 PC、源槽数、目的槽数、存储角色和[清零语义](../cpu/zero_idiom_info.hh)。其后先源后目的，各按译码槽序写 `<HH4B`。字段是原始索引、展平索引、原始类、展平类、是否指令临时寄存器、原始类是否已展平。类号 0 至 7 依次对应整数、浮点、向量、向量元素、向量谓词、矩阵、条件码和杂项，255 表示无效槽。重复槽保留。展平身份取自执行前，包含当时的 x87 栈映射。

- 写者可按核顺序恢复。以展平类别和索引为键，先查询源，再用当前成功成员更新目的。无效槽跳过。指令临时寄存器只能引用当前宏内的写者。遇到未知写者就停止追溯。共同切点不清空写者，恢复 ROI 入口关系时要先处理前序。
- 存储角色 0 至 3 依次为无、整条存储、写地址、写数据。拆分存储保留两个成员，实际请求附在发出写入的数据成员上。不要跨故障前缀与重试拼接。
- 槽位表示声明的操作数。容器不保存值，单凭目的槽不能证明条件写回改变了架构寄存器。

### 请求和翻译

[请求表](fst_memory_requests.hh)每个非零长度数据访问对应一行 `<QIIQQII`，依次为序号、微 PC、属性、原始请求标志、字节掩码、上下文和请求者。请求者编号只在本次装配内有效。仅 `Complete` 证明字节掩码完整。按原始标志识别 `LOCKED_RMW`，区分软件预取和 `NoAccess` 地址检查。

- [地址令牌](fst_address_observation.hh)在主标志位 15 有效时查 `.vmap`。用首片物理地址低 12 位恢复页内偏移。执行时的地址空间根取 `.asmap` 中不晚于当前序号的最后一个切换点。
- [数据翻译](fst_dynamic_translation_writer.hh)按字典定义和动态绑定编码。标签 1 定义映射，2 绑定成员与分片，255 为统计尾部。令牌相同且映射与执行根未变时可复用上一次绑定。映射编号零表示未知。跨页按各片计算，后一页的物理地址可以不连续。
- [取指映射](fst_instruction_translations.hh)用 `<QQ4BI` 标注首个适用序号、译码根、状态、原因、页数、首片长度和保留位，沿用到下次变化。状态 0、1、2 依次为未知、已映射、硬件入口。每页 `<12QH3B3x` 保存翻译来源、遍历根、虚实页基址、八个页表项地址、PCID、页位数、路径层数及标志。已知叶映射可以缺少路径。

### 异常与调度

[入口表](fst_retirement.hh)使用 56 字节头和 48 字节行 `<QIIQQQIHH`。各列为序号、主记录校验、标志、PC、故障 VA、错误码、微 PC、原因和向量。

- 标志 4 记录客体接受异常或中断的边界，序号指向下一条成功成员，可以等于 `records`。故障成员不占成功序号，模拟器内部重试不生成接受事件。原因 1 至 8 依次为页故障、外部中断、NMI、SMI、INIT、SIPI、陷阱和其他故障。仅页故障解释 VA。没有错误码时该字段为全 1。
- 标志 1 和 3 绑定成功执行的硬件入口成员，3 另指示此前有被放弃的页故障前缀。接受事件和硬件成员可以共享序号，不能假设一一对应。

[调度探针](scheduler.cc)按[内核配置](ftc_linux.py)观察任务身份。[线程计划](thread_plan.py)验证生存期、切换、阻塞和唤醒因果。`thread-state.plan` 中 `EVENT` 的前四列为事件号、核号、成功成员序号和 PC。测量位按统一 ROI 切分。跨核约束只覆盖可证的调度关系。

[封包器](seal.py)核对参与者、共同切点、局部 Marker、宏跨度、布局索引、请求序号和硬件入口，校验临时块 CRC32，按解压后的内容生成块与成员 SHA-256。一次采集不能证明另一次执行具有相同的页分配、调度和前序路径。
