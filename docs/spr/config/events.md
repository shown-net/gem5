# 模型统计路径与读数

[配置入口](README.md) · [事件声明](../../../configs/spr/events.yaml) · [ROI 边界](../doc/roi.md) · [统计口径](observation.md)

## 从声明到对象

每项的相对路径和说明由事件表维护。CPU 按面板选择事件映射及其依赖，也可在 `gem5.paths` 中指定实例全路径。[路径绑定](../../../configs/spr/stat_paths.py)遍历实际实例，同一路径只采一次。显式全路径可直接指向表外已注册计数器，必须使用实际实例编号。仅选共享统计时，核内可选观察器保持关闭。主事件队列的计数由显式请求的 `eventq` 路径开启。

| 归属 | 相对路径的起点 |
|---|---|
| `core` | 工作核的 O3 实例 |
| `private` | 每核 L1 控制器，私有 L2 使用其 `L2cache.` 子对象 |
| `llc` | 每个 home 的 `L2cache`，包括实例编号的前导零 |
| `m2m` | Ruby 的每个 `memory_interfaces` 实例，共享命令选择和真实端口等待 |
| `memory`、`network` | 各内存控制器和 Ruby 网络 |
| `board`、`global` | 当前板和全局统计 |

## 绑定、范围和端点

[Marker](../../../src/cpu/o3/probe/calibration_marker.cc)处理参与核的退休边界。各工作核采自己的局部窗口，共享统计从最早 START 到最晚 END。协调核模式下，采样核统计使用协调窗口。

[绑定器](../../../src/sim/calibration_stats.cc)拒绝未注册路径和不支持的类型。模型不适用的项保留 `not_applicable`。缺测、来源不完整和有效零值分别解释。退休指令直接读 `INST_RETIRED.ANY`。标量、向量和矩阵保留两端原值，向量和矩阵按轴标签与下标逐项处理。

累计项取 END 减 START。声明 `mode: end` 的存量、在途数和绝对时钟取 END。时钟单位使用 `tick` 和 `cycle`，累计并行占用按加权周期解释。
