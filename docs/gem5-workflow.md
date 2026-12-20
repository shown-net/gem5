# gem5 SPR 开发与发布

## 源码与版本

官方 gem5 v26.0.0.0 的提交为 `fed0e07e930fecf1e73dce94dd44e69a5bf70c46`。
`calibration-dev` 维护完整的 SPR 源码、时序参数和可选的 FTC 观测。
CPU 工程通过 gitlink 固定这个仓库。原 `calibration-deploy` 工作树只供历史核对，
不参与准备、构建、采集和封装。修改历史树、增加工作树、提交与推送均按用户授权执行。

| 归属 | 实现与边界 |
|---|---|
| gem5 | [时序部件](spr/doc/README.md)、[三张模型表](spr/config/README.md)、[SPR 装配函数](../src/python/gem5/components/spr.py)、详细核退休事实与可选 [FTC](../extras/ftc/README.md) |
| 调用方 | 板级、运行环境、内存容量、核数、客体 ISA、KVM 交接、窗口策略、统计选择和发布 |
| FastSim 审阅包 | `gem5-collection/v26` 保存官方基点、分组差异、纯新增源码和可选扩展。作者自行接入平台和读取器 |

## 构建和共享

X86 模型使用 Intel XED v2026.08.23 安装目录的头文件与 `lib/libxed.a`，
由 `XED_ROOT` 传入。跨拍状态机使用仓内 [Boost.Ext SML](../ext/boost/README.md)，
无需动态库。MESIF、O3、MMU 和时序表随同一棵源码树维护。启用 FTC 时，在
SCons 的 defconfig 和构建两步都传 `EXTRAS=$PWD/extras/ftc`。
去掉扩展时两步都传 `EXTRAS=`，清除 SCons 保存的上次选择。
编入扩展后，平台仍需显式创建采集对象。

先修改 dev，在该树核对行为。通过审阅包的 `scripts/export_gem5.py` 导出到新目录，
再用 `scripts/prepare_gem5.py` 从官方对象重建，比较 Git tree。
已提交的开发版本由 commit 和 tree 共同定位。包含未提交源码的审阅快照单列
`source_tree`，接收者凭官方提交和审阅包就能恢复。正式更新 CPU gitlink 前先确认
目标提交包含所需源码且接收端可取。发布前分别检查工作树、暂存区、实际远端和二进制。

## 历史标签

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

他人的 gem5 已提交历史通过本仓库的本地 remote `yinhaolang` 获取，
Git Graph 直接选择 `yinhaolang/yinhaolang`。实时文件和未提交修改通过
根目录的 `yinhaolang` 软链接只读查看。见[只读参考入口](yinhaolang-gem5-spr.md)。
