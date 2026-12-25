# Sapphire Rapids 时序模型与配置

[版本日志](CHANGELOG.md) · [开发与发布](../gem5-workflow.md)

从[整机总览](doc/README.md)看一条读指令怎样影响后续乘法和退休。查某个部件时，可以直接用[组件目录](doc/README.md#按组件查阅)。[整机结构图源](doc/figures/spr-golden-cove-8457c.drawio)标出默认结构、连接与容量。

| 要了解的内容 | 阅读入口 |
|---|---|
| 全局时间、同拍顺序、请求重试和核心唤醒 | [模拟时间与状态推进](doc/timing.md) |
| 一条 x86 指令怎样产生依赖、资源需求和结果 | [指令表示](doc/x86.md) · [执行服务与指令配置](config/instructions.md) |
| 从全系统启动到详细执行和观测 | [KVM 交接](doc/kvm.md) · [检查点与恢复](doc/checkpoint.md) · [ROI 与观测边界](doc/roi.md) |
| 默认值、板级装配与参数作用点 | [配置入口](config/README.md) · [结构参数](config/parameters.md) |
| 每项统计从哪里取、何时计数 | [选择器与读数](config/events.md) · [模型观测与资源收支](config/observation.md) |

## 版本与范围

[开发与发布](../gem5-workflow.md)说明 dev 的版本与构建边界。[板级入口](../../configs/spr/fs_x86_guest.py)将外部传入的处理器、内存、时钟和窗口条件与本仓三表一起装配。CPU 工程负责构建、准备初态、选择观测和发布结果。复查时使用该次二进制与实际配置，部件文档的时间例子只用于推演机制。
