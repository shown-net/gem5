# gem5 校准分支与发布

本页维护常设 gem5 工作树的代码归属、同步与发布规则。
构建和采集见 [CPU 工作流](../../../docs/workflows.md)。
[SPR 模型入口](spr/README.md)由 dev 维护。[整机总览与组件目录](spr/doc/README.md)介绍各部件怎样推进、相互等待和交付结果，[正式配置](spr/config/README.md)维护结构、指令和模型统计三张表。CPU 工程直接读取这些文件，负责板级装配、运行覆盖、面板选择与 PMU 对照。

## 工作树与代码归属

常设两棵工作树。`components/gem5-spr-dev` 检出 `calibration-dev`，
`components/gem5-deploy` 检出 `calibration-deploy`。两棵树共享提交、分支、
remote 和 Git 配置，各自拥有 HEAD、index、源码修改与 `build/X86/`。
增加工作树须由用户明确授权。清理时先核对工作和运行状态，再保留实际需要的结果与版本证据。

| 分支 | 当前职责 |
|---|---|
| `calibration-dev` | 默认校准研发。负责 x86 语义、O3 时序、Ruby 协议、Team/copies 窗口、HANDOFF 及 `stats.json` |
| `calibration-deploy` | 暂停新采集。封存的 Marker FTC 可在 FastSim M13 独立回放 |

公共能力按实际行为划分，不能仅按文件划分。dev 新增实现不得引用或依赖
FST/FastSim 的监听、退休账本、请求保留、格式或启动器。
`RETIRED_LOAD_MISS_V2` 和部署用失效／写回诊断保留在 deploy。

## dev 构建环境

构建 `calibration-dev` 的 SPR 模型必须具备 [Boost.Ext SML 1.2.0](../ext/boost/README.md)。这是跨拍状态机的 C++ 编译期依赖：仓库自带 `ext/boost/sml.hpp`，SCons 已将 `ext/` 加入头文件搜索路径。准备构建源码时须保留该头文件；完整检出后无需另装 Boost 或设置 SML 环境变量，运行 `gem5.opt` 也不需要 SML 动态库。此要求不适用于 `calibration-deploy`。

## v26 阶段标签

官方 v26.0.0.0 基点为 `fed0e07e93`。以下为本地带说明标签，表中的短名均以
`spr/v26/` 为前缀。前三阶段是两条分支的共同历史。阶段标识记录源码边界，
二进制、测试、部署和远端可用性分别确认。

| 标签短名 | 阶段内容 | 原阶段末提交 |
|---|---|---|
| `01-port` | x86、KVM、SPR O3 与 Ruby 移植，恢复 Marker 和观测 | `6058310931` |
| `02-mesif` | MESIF 三层协议、REP 读和一致性观测 | `e995ae3ccc` |
| `03-xed-lsq` | XED、访存依赖、LSQ 和 RDPMC，dev 与 deploy 从此分开 | `6d6ab62485` |
| `04-roi-stats` | dev 的 LSL、团队和副本交接、ROI 统计 | `c93729c9e7` |
| `05-sml` | dev 的局部状态机、O3、Ruby 服务与差分初态 | `146ab2d1bb` |
| `deploy/01-team-fst` | 部署侧 OpenMP、Team FST 和 M9 | `9d8db741d4` |
| `deploy/02-stats` | 部署侧 Marker、TaoTrace 与统计 | `edb32581e7` |

原提交号仅用于辨认旧记录。历史阶段保留对应的完整源码树，重写后以新标签定位。
修改模型表时先保存对应的 dev 版本，再由 CPU 更新 gitlink 固定 dev，在 [source.yaml](../../../configs/gem5/source.yaml) 固定 deploy。

## 修改与同步

日常源码修改和校准验证默认只在 dev 进行。修改 deploy 或在两树间同步均须
获得用户明确授权。明确要同步时，先核对实际基线、改动范围、消费者和验证范围，
再按依赖选择来源提交或拆出需要的补丁。涉及 Marker、TaoTrace、统计接口和 FST 时，
按两树各自的版本核对采集行为、文件格式及重放入口。

统计采集使用 [ROI 窗口](../../../docs/controlled-environment.md)
及 `stats.json`。dev 在退休路径校验 ROI，在[统计实现](../src/sim/calibration_stats.cc)确定差值、终值与适用状态。CPU 负责选择统计、发布第 2 版窗口和按条件配对。

deploy 保留冻结参数和独立的统计、FST 接口。CPU 的[恢复入口](../../../src/collection/gem5/shared.py)只允许 dev 使用当前 HANDOFF。
恢复部署采集前需单独同步 KVM 计时、MMIO 完成与端点语义，核对 RuntimeReady、HANDOFF 和 FTC 收据对运行条件的识别，再验证同一窗口的统计与轨迹边界。

操作前在对应工作树核对：

```bash
source /data01/xuhaoen/.agent_cli_auth/env.sh
git worktree list
git status --short --branch
git symbolic-ref --short HEAD
git log --left-right --oneline calibration-dev...calibration-deploy
```

先保留已有 index、工作区和未跟踪文件。提交只包含本次已授权的改动，
使用 gem5 的组件标签并说明行为及实际验证。共享历史默认追加提交；
重写、提交和推送均按用户当前授权执行。上游 PR 继续遵循仓库的官方贡献规则。

## 远端与发布

`origin` 是本地研发与部署分支的远端，`upstream` 是官方 gem5。
推送前查询远端实际提交，并核对 fetch 是否覆盖两个 calibration 分支；
设置 upstream 本身不保证本地远端跟踪引用已刷新。

```bash
git config --get-all remote.origin.fetch
git ls-remote --heads origin refs/heads/calibration-dev refs/heads/calibration-deploy
```

若 fetch 只覆盖其他分支，应在已授权配置调整时补齐 calibration 分支的
跟踪范围。领先、落后和分叉以实际提交关系判断；非 fast-forward 不能
当作普通 push。保留双方历史或替换远端历史须明确选择，不能自动强推。

commit 保存代码，push 同步远端；完成该版本已授权的验证后才认定为部署
版本。实际部署固定具体提交，必要时增加发布 tag，记录验证边界。
源码提交、现存二进制、已推送分支与可部署版本分别核对。

他人的 gem5 已提交历史通过本仓库的本地 remote `yinhaolang` 获取，
Git Graph 直接选择 `yinhaolang/yinhaolang`。实时文件和未提交修改通过
根目录的 `yinhaolang` 软链接只读查看。见[只读参考入口](yinhaolang-gem5-spr.md)。
