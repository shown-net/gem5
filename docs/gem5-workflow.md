# gem5 SPR 开发与发布

## 源码与版本

官方 gem5 v26.0.0.0 基点为 `fed0e07e930fecf1e73dce94dd44e69a5bf70c46`。
SPR 在 `calibration-dev` 一条主线上开发。日常读最新源码用分支，引用某一阶段用固定标签。
[中文更新日志](spr/CHANGELOG.md)按版本说明模型变化和比较条件，英文技术提交记录各笔实现及其动机。

```bash
git tag --list 'spr/v*' --sort=-version:refname
git log --oneline --decorate fed0e07e93..HEAD
git show spr/v1.0.0:docs/spr/CHANGELOG.md
git diff --stat spr/v1.0.0..HEAD -- configs/spr src
```

## 版本规则

SPR 标签使用 `spr/vMAJOR.MINOR.PATCH`，与上游 gem5 和可选轨迹格式分别编号。

| 位次 | 何时递增 |
|---|---|
| MAJOR | 维护者确定模型进入新一代，例如整体替换核心建模体系 |
| MINOR | 新增能力、演进模型机制、重新校准时序或进行重要重构 |
| PATCH | 修正偏离既定设计的实现、统计或构建错误，或进行维护 |

同批改动取最高级别，低位归零。修复也可能改变周期和计数，日志须说明受影响的路径。
正式版本提供可引用的源码边界，验证范围以具体实验记录为准。

## 发布一个参考版本

1. 按技术主题在主线上提交实现、参数和部件文档。值得跨版说明的变化写入 `Unreleased`。
2. 选定参考点后，核对与上一版本的净变化。整理本版日志，写明源码截止日期、机制和比较条件，保留空的 `Unreleased` 供后续开发使用。
3. 将日志随本版最后一笔技术改动提交，在该提交创建带说明的固定标签。已发布标签不移动，后续修正另发版本。
4. 发布时核对目标提交和远端分支，显式推送主线及本次标签。读者可以直接对照两个标签的源码。

## 模型与运行环境

[时序部件](spr/doc/README.md)、[三张模型表](spr/config/README.md)、[板级入口](../configs/spr/fs_x86_guest.py)和[装配函数](../src/python/gem5/components/spr.py)随 gem5 维护。
CPU 工程独立管理宿主调度、负载和输入、客体环境、交接位置、检查点及结果发布。
跨机复现时同时提供 CPU 提交和 gem5 标签或提交，说明本地改动，并核对实际 gem5 Build ID、模型配置和观测窗口。

X86 模型通过 `XED_ROOT` 使用 Intel XED v2026.08.23 的头文件和 `lib/libxed.a`。
跨拍状态机使用仓内 [Boost.Ext SML](../ext/boost/README.md)，无需动态库。
启用 [FTC 扩展](../extras/ftc/README.md)时在 SCons 的 defconfig 与构建两步均传 `EXTRAS=$PWD/extras/ftc`，停用时两步均传 `EXTRAS=`。
编入扩展后，平台仍需显式创建采集对象。

## FTC 生产端

从 `spr/v1.0.0` 的实现继续演进，参考 `gem5-ftc/patches/capture.patch`
（SHA-256 `a2a0076ba0e0e5b284beb1a6f720b34b9d9bfab80f4faab361d8b60ab0832a30`）
和 `capture/plan.py`。核与 MMU 提供退休和地址事实，扩展负责 FST v7、调度依赖和 FTC v2 封装。
构建前无需再次应用补丁。

[SPR 采集入口](../configs/spr/ftc.py)沿用 HANDOFF 和 Marker。各参与者在自己的 START 核实身份。
首个 START 是公共预热的最后一条指令，其他核可以稍后到达。最后一个 END 停止所有流，COMPLETE 只用于退出。
`both` 保留逐核和共享统计，同时生成 `capture.ftc`。核对端点、任务归属、切换与唤醒因果和容器成员。
回放端自行选择模型并评价结果。

本地工作区如需查看其他实现，见[只读参考入口](yinhaolang-gem5-spr.md)。
