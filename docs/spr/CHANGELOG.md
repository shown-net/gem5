# SPR 模型更新日志

[模型导读](README.md) · [版本与发布](../gem5-workflow.md)

版本号标识 SPR 模型源码，官方基点为 gem5 v26.0.0.0。下列日期按各阶段最后一笔原始改动计算。
对照历史实现时，在对应的 `spr/vX.Y.Z` 标签内阅读本页及其链接。实验结论还需核对构建、配置、输入和窗口。

## Unreleased

## 1.1.0 · 功能观测与存储时序

源码截止于 2026-12-25。

### 可选 FTC 导出

[FTC 扩展](../../extras/ftc/README.md)将容器从 v1 升至 v2。沿用现有 Marker，各工作线程在自己的 START 确认身份，在 END 核对归属。
第一个 START 属于公共预热的末尾，最后一个 END 结束采集。切换和唤醒依赖跨越预热边界连续记录。
`both` 与 `stats` 沿用同一组本地窗口和共享计数，`both` 另行生成 `capture.ftc`。

### 跨拍推进与缓存行读取

[局部状态机](doc/timing.md)按阶段记录服务进度。读操作分别记录请求轮次和已覆盖的字节，服务冲突时保留尚待处理的部分。
[读路径](doc/load.md)跟踪与原请求脱离的缓存行读取。等待更早写地址时保留翻译，查找期限已过时重新检查，未完成的查找可独立重试。

### 共享缓存与 DDR5

分开处理控制消息和数据响应。LLC 使用 BIP 插入策略，需求读返回后延迟回收读位置。
[内存控制器](../../src/mem/mem_ctrl.cc)在 Bank 可以激活时重新检查排队请求。
[DRAM 接口](../../src/mem/dram_interface.cc)细化子通道选择、Bank 冲突和错开的同 Bank 刷新。

### 跨版本比较

栈引擎恢复、迟到来源、IQ 栅栏阻塞和 L1 填充服务的部分同名计数改变了触发条件。
比较前按[观测说明](config/observation.md)核对计数对象和单位。读取轨迹时单独核对 FTC 容器版本。

## 1.0.0 · SPR 全系统时序模型

源码截止于 2026-12-20。

### 全系统执行与一致性

在 gem5 v26 上接入 [x86/KVM 交接](doc/kvm.md)、SPR O3 和 Ruby。三级 [MESIF](doc/coherence.md)处理私有缓存、共享目录与跨核供数。
REP 字符串复制支持成对读取。

### 指令、访存与观测窗口

用 [XED](doc/x86.md)识别编码和操作数，细化执行动作与访存依赖，支持 RDPMC 和 LSL。
[ROI 观测](doc/roi.md)区分交接发起者与各参与线程，在各自的窗口边界记录退休状态和选定统计。

### 跨拍推进与检查点

以局部状态机记录流水级资源、操作数就绪、执行和恢复进度，活跃核心保持逐拍仲裁。
[检查点恢复](doc/checkpoint.md)复用共享内存基底，按页保存 HANDOFF 差分，在详细执行开始前恢复对象现场。

### 非临时写与系统服务

[写路径](doc/store.md)为非临时写建模合并位置与发布过程，处理 MMX 状态和 REP 行内进度。
增加 Linux 系统调用、缺页等服务观测，补入中断抑制、CLAC、STAC 和短 REP MOVSB/STOSB 路径。

### 模型表和板级入口

统一三级 MESIF 的配置与协议命名。[板级入口](../../configs/spr/fs_x86_guest.py)结合平台输入，装配
[结构参数](../../configs/spr/microarchitecture.yaml)、[指令服务](../../configs/spr/instructions.yaml)和[事件定义](../../configs/spr/events.yaml)。
外部 CPU 工程负责工作负载、运行条件和采集。阅读部件实现可从[整机总览](doc/README.md)进入。
