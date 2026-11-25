# yinhaolang gem5 只读参考

在当前 gem5 仓库中使用本地 remote `yinhaolang`，读取
`/data00/yinhaolang/FastSim/gem5-spr` 的已提交历史。
仅跟踪来源的 `refs/heads/yinhaolang`，对应本仓库的
`refs/remotes/yinhaolang/yinhaolang`。不检出或合并该分支，不修改对方仓库。
该 remote 的 push URL 已禁用。

## Git Graph

直接在当前 gem5 仓库的 Git Graph 中刷新，开启远端分支显示，
选择 `yinhaolang/yinhaolang` 或所有分支。无需添加另一个仓库、
创建多根工作区、配置递归扫描或打开对方目录。

## 更新来源

在本 gem5 工作树中执行：

```bash
source /data01/xuhaoen/workspace_agent_env/tools.sh
git fetch --no-tags --no-recurse-submodules yinhaolang
git log -1 --oneline yinhaolang/yinhaolang
```

跟踪引用在 fetch 时更新。要查看实时文件，请使用下方的本地入口。

## 实时文件和未提交修改

本工作树的 [yinhaolang](../yinhaolang/) 软链接直接指向 `/data00/yinhaolang`。
通过 [gem5 源码](../yinhaolang/FastSim/gem5-spr/) 查看对方实时文件和未提交修改。
该链接在本地 `.git/info/exclude` 中排除，不参与构建或采集。

```bash
GIT_OPTIONAL_LOCKS=0 git -C yinhaolang/FastSim/gem5-spr status --short --branch
```

按工作区约定只读查看，不修改对方文件、Git 引用或 index，
不运行构建、仿真或采集，不遍历认证和 Agent runtime 目录。
软链接本身不提供操作系统写保护。
