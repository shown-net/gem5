# 模型统计选择器与读数

[配置入口](README.md) · [events.yaml](events.yaml) · [ROI 与观测边界](../doc/roi.md) · [计数端点与资源收支](observation.md)

`gem5` 下每个键是一条逻辑路径，`description` 说明计数对象，`unit` 保留输出单位。表只描述可选择的统计。实际是否注册、窗口是否有该项和本次值是否为零，须分开判断。

## 从选择器到对象

| 键的起点 | 条目数 | 在当前板级上的展开 |
|---|---:|---|
| `{core}` | 750 | 工作核 n 的 `board.processor.switch<n>.core.` |
| `{controller}` | 76 | `board.cache_hierarchy.ruby_system.l1_controllers<n>.`，包括 Sequencer、私有阵列与控制器 |
| `{l2_controller}` | 110 | 逻辑前缀 `l2_controllers<n>.cache.` 在三级 MESIF 下改取同核的 `l1_controllers<n>.L2cache.` |
| `{llc}` | 44 | 各 home 的 `l3_controllers<bank>.L2cache.`。按已构造的控制器列表遍历，并保留实际对象名的数字补位 |
| 其他路径 | 51 | 含网络、全局时钟、内存控制器等。仅 `board.memory.mem_ctrl*.` 这一前缀按实际控制器展开，明确给出的子通道名原样使用 |

核号和 bank 号替换尖括号中的占位符。取回每个对象的实际路径后去重。例如 `{l2_controller}cache.l2DemandBlockedCycles` 在工作核 1 对应 `board.cache_hierarchy.ruby_system.l1_controllers1.L2cache.l2DemandBlockedCycles`。协议机名里的 L2 是共享端角色，和这里每核的数据阵列分开。多核时要保留每个私有实例，汇总共享流量时每个 bank 只计一次。

## 绑定、范围和端点

[calibration_stats.cc](../../../src/sim/calibration_stats.cc) 的 `windowForStat` 按路径把私有项交给相应核，其他项放进任务窗。[Marker](../../../src/cpu/o3/probe/calibration_marker.cc) 在目标标记退休时采样。同一条指令的分配、发射、写回和退休可以属于不同窗口。

1. `bindStat` 先按模型适用性筛选，再找注册项。被禁用或当前配置不适用的项标为 `not_applicable`，未注册或不支持的统计可能为 `unavailable`。只对端点齐全且 `status=ok` 的有限值计算。
2. `counterSource` 将 `INST_RETIRED.ANY` 指向 `commitStats0.numInsts`，`tma.frontendAmbiguous` 和 `tma.frontendBackendOverlap` 分别指向 `tma.frontendOnlyEmpty` 和 `tma.overlapEmpty`。别名不能和来源相加。
3. `usesEndValue` 规定终值项。例如 `simFreq`、`finalTick`、时钟周期、`.tma.`、[`.linuxService.`](observation.md#linux-系统服务) 组和指定的在途状态用 `mode=end` 取 `end`。累计量一般用 `mode=delta` 取 `end − start`。不能单凭字段名中的 Live 或 Occupied 推定读法。做收支检查时还要取两端存量之差。
4. 标量直接读。向量和矩阵按 `shape`、各轴标签和下标对齐，逐元素取值。网络按虚网、内存按 bank、队列按深度拆开的统计不可混作一个标量。缺少分量时不能补零。

## 单位与计数资格

- `tick`、`ticks` 按全局 Tick 计。`ticks/second` 是时间基准，`ticks/cycle` 是对应时钟的周期。将 Tick 换成本域周期前要先找到该对象的时钟。
- `cycle`、`cycles` 读所属对象的周期。`entry-cycles`、`request-cycles`、`walk-cycles` 累计每拍的占用数量。两项并行占用三拍会产生六个占用拍，忙时只有三拍。
- `count` 要按描述区分请求、片段、授予、活动起点或退休指令。`attempts` 可包含失败尝试。`operations` 和 `slots` 分别按动作和槽位解释。试一次、被拒、重试获准可以产生两次尝试和一次接纳。
- 例如 `{core}UOPS_EXECUTED.THREAD` 在实际启动时增加，端口在授予时已收费。读点失约、重授予及撤销的例子见[模型观测](observation.md#从端口授予到执行启动)。
