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
| MINOR | 维护者明确指定阶段里程碑，PATCH 归零 |
| PATCH | 每次日常正式发布递增一次，包括机制、参数、口径调整与修复 |

改动类别不自动触发升段。高位递增时低位归零。日志说明受影响的执行路径和比较条件。
正式版本提供可引用的源码边界，验证范围以具体实验记录为准。

## 发布一个参考版本

1. 按技术主题在主线上提交实现、参数和部件文档。值得跨版说明的变化写入 `Unreleased`。
2. 选定参考点后，核对与上一版本的净变化。整理本版日志，写明源码截止日期、机制和比较条件，保留空的 `Unreleased` 供后续开发使用。
3. 将日志随本版最后一笔技术改动提交，在该提交创建带说明的固定标签。已发布标签不移动，后续修正另发版本。
4. 核对本地标签、最后一笔技术提交和工作树。需要对外发布时，另行核对远端分支并显式推送主线和本次标签。CPU 工程独立选择已可获取的兼容提交。

## 模型与运行环境

[时序部件](spr/doc/README.md)、[三张模型表](spr/config/README.md)、[板级入口](../configs/spr/fs_x86_guest.py)和[装配函数](../src/python/gem5/components/spr.py)随 gem5 维护。
CPU 工程独立管理宿主调度、负载和输入、客体环境、交接位置、检查点及结果发布。
跨机复现时同时提供 CPU 提交和 gem5 标签或提交，说明本地改动，并核对实际 gem5 Build ID、模型配置和观测窗口。

X86 模型通过 `XED_ROOT` 使用 Intel XED v2026.08.23 的头文件和 `lib/libxed.a`。
跨拍状态机使用仓内 [Boost.Ext SML](../ext/boost/README.md)，无需动态库。

## 复核参考版本

从 gem5 仓库根目录确认当前源码。第一条命令应显示要引用的标签，第二条应没有输出。若有本地改动，另行记录差异。上游的 `gem5 --version` 不标识 SPR 模型版本。

```bash
git describe --exact-match --match 'spr/v*' HEAD
git status --short
git rev-parse HEAD
```

SPR 使用 [X86_MESIF_Three_Level](../build_opts/X86_MESIF_Three_Level)，启用 x86、KVM 和三级 MESIF。普通的 `build_opts/X86` 选择另一套一致性协议。仅阅读或验证核内时序时，先看[一条读及其消费者](spr/doc/README.md#核心怎样算出周期)和[机制对照](spr/doc/timing.md#怎样验证时序改动)。

加载工作区环境后，从 **CPU 工程根目录** 运行以下示例。构建入口选用 dev 工作树的当前源码，配置 XED 和一致性协议。若要构建带断言的版本，将命令和二进制路径中的 `fast` 改为 `opt`。

```bash
python -B -m src.cli build gem5 --binary fast
readelf -n components/gem5-spr-dev/build/X86/gem5.fast | grep 'Build ID'
```

独立使用 gem5 仓库时，先准备好 gem5 构建依赖、支持 KVM 的 Linux 环境及上述 XED 开发包。以下命令从 **gem5 根目录** 配置单独的构建目录。使用与 SCons 匹配的 Python，设置好 `XED_ROOT`。

```bash
python3 -m SCons defconfig build/SPR build_opts/X86_MESIF_Three_Level \
    XED_ROOT="$XED_ROOT" EXTRAS=
python3 -m SCons -j 8 build/SPR/gem5.opt \
    build/SPR/unittests.opt/cpu/o3/ready_order.test.xml \
    XED_ROOT="$XED_ROOT" EXTRAS=
```

GTest 检查局部状态和仲裁顺序。全系统验证还需要客体、工作负载、交接初态和观测窗口。用[实际配置与每核起止](spr/doc/README.md#怎样确认一次全系统结果)核实执行条件，保留二进制 Build ID，再解释周期和统计差异。

## FTC 生产端

从 `spr/v1.4.0` 起，同一份 X86 MESIF 构建提供两条独立路径。CPU 工程以 `collect --only gem5` 采集 O3 时序统计，以 `ftc` 从 HANDOFF 启动 [NonCaching 功能板](../configs/spr/ftc.py)。`spr/v1.3.2` 仅提供前一条路径，升级后需重新构建。

[FTC 生产端说明](../src/ftc/README.md)定义容器契约、统一 ROI 和读取接口。选择读取器时核对容器内部契约，SPR 版本号与轨迹格式独立演进。

本地工作区如需查看其他实现，见[只读参考入口](yinhaolang-gem5-spr.md)。
