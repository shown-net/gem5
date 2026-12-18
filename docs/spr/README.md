# Sapphire Rapids 时序模型与配置

从[整机总览](doc/README.md)看一条读指令怎样影响后续乘法和退休。查某个部件时，可以直接用[组件目录](doc/README.md#按组件查阅)。[整机结构图源](doc/figures/spr-golden-cove-8457c.drawio)标出默认结构、连接与容量。

| 要了解的内容 | 阅读入口 |
|---|---|
| 全局时间、同拍顺序、请求重试和核心唤醒 | [模拟时间与状态推进](doc/timing.md) |
| 一条 x86 指令怎样产生依赖、资源需求和结果 | [指令表示](doc/x86.md) · [执行服务与指令配置](config/instructions.md) |
| 从全系统启动到详细执行和观测 | [KVM 交接](doc/kvm.md) · [检查点与恢复](doc/checkpoint.md) · [ROI 与观测边界](doc/roi.md) |
| 默认值、板级装配与参数作用点 | [配置入口](config/README.md) · [结构参数](config/parameters.md) |
| 每项统计从哪里取、何时计数 | [选择器与读数](config/events.md) · [模型观测与资源收支](config/observation.md) |

## 版本与范围

这里记录基于 gem5 v26.0.0.0（`fed0e07e93`）的 `calibration-dev`，核对到 `2a0ea25a18`。跨拍状态的变更可查 `146ab2d1bb`，非临时写与 MMX 可查 `7a4e6b29f6`。复查其他版本时需要同时核对源码、配置和计数点。

本仓给出模型、默认配置和事件定义。外部调用方负责板级装配、核数、内存容量、初态、运行覆盖及采样选择。文中的时间例子用于推演模型行为。
