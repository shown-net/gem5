# 模型统计路径与读数

[配置入口](README.md) · [事件声明](../../../configs/spr/events.yaml) · [ROI 边界](../doc/roi.md) · [资源收支](observation.md)

## 从声明到对象

每项填写 `description`，省略的 `unit`、`mode` 和 `diagnostic` 分别为 `count`、`delta` 和 `false`。[路径绑定](../../../configs/spr/stat_paths.py)遍历实际实例，同一路径只采一次。

| 归属 | 相对路径的起点 |
|---|---|
| `core` | 工作核的 O3 实例 |
| `private` | 每核 L1 控制器，私有 L2 使用其 `L2cache.` 子对象 |
| `llc` | 每个 home 的 `L2cache`，包括实例编号的前导零 |
| `memory`、`network` | 各内存控制器和 Ruby 网络 |
| `board`、`global` | 当前板和全局统计 |

## 绑定、范围和端点

[Marker](../../../src/cpu/o3/probe/calibration_marker.cc)处理参与核的退休边界。各工作核采自己的局部窗口，共享统计从最早 START 到最晚 END。协调核模式下，采样核统计使用协调窗口。

[绑定器](../../../src/sim/calibration_stats.cc)拒绝未注册路径和不支持的类型。模型不适用的项保留 `not_applicable`。缺测、来源不完整和有效零值分别解释。退休指令直接读 `INST_RETIRED.ANY`。标量、向量和矩阵保留两端原值，向量和矩阵按轴标签与下标逐项处理。

累计项取 END 减 START。声明 `mode: end` 的存量、在途数和绝对时钟取 END。验证资源守恒时计算 START 存量加窗口进入数减退出数，并与 END 存量比较。时钟单位使用 `tick` 和 `cycle`，累计并行占用按加权周期解释。
