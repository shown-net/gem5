# gem5 校准分支与发布

本页维护两棵 gem5 工作树的代码归属、同步与发布规则。
构建和采集见 [CPU 工作流](../../../docs/workflows.md)。

## 工作树与代码归属

常设两棵工作树。`components/gem5-spr-dev` 检出 `calibration-dev`，
`components/gem5-deploy` 检出 `calibration-deploy`。两棵树共享提交、分支、
remote 和 Git 配置，各自拥有 HEAD、index、源码修改与 `build/X86/`。
增加工作树须由用户明确授权。清理时先核对工作和运行状态，再保留实际需要的结果与版本证据。

| 分支 | 当前职责 |
|---|---|
| `calibration-dev` | 默认校准研发。负责 x86 语义、O3 时序、Ruby 协议、Team/copies 窗口、HANDOFF 及 `stats.json` |
| `calibration-deploy` | 显式部署目标。负责 FST/M9 采集、重放支撑和专用诊断，统计结果使用 `stats.json` |

公共能力按实际行为划分，不能仅按文件划分。dev 新增实现不得引用或依赖
FST/FastSim 的监听、退休账本、请求保留、格式或启动器。
`RETIRED_LOAD_MISS_V2` 和部署用失效／写回诊断保留在 deploy。

## 修改与同步

日常源码修改和校准验证默认只在 dev 进行。修改 deploy 或在两树间同步均须
获得用户明确授权。明确要同步时，先核对实际基线、改动范围、消费者和验证范围，
再按依赖选择来源提交或拆出需要的补丁。涉及 Marker、TaoTrace、统计接口和 FST 时，
按两树各自的版本核对采集行为、文件格式及重放入口。

本轮 ROI 结算、任务整体窗及 `stats.json` 通过当次授权同步至 deploy。FST/M9 仍由
deploy 的独立采集入口发布。 [统计与 FST 的窗口](../../../docs/simulation/gem5-runtime.md#统计范围与跨源对照)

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

旧 `yinhaolang` 的来源记录见[历史导入说明](yinhaolang-gem5-spr.md)。
