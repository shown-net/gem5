# gem5 SPR 开发与发布

## 源码与版本

官方 gem5 v26.0.0.0 的提交为 `fed0e07e930fecf1e73dce94dd44e69a5bf70c46`。
`calibration-dev` 维护完整的 SPR 源码、时序参数和可选的 FTC 观测。
CPU 工程通过 gitlink 固定这个仓库。原 `calibration-deploy` 工作树只供历史核对，
不参与准备、构建、采集和封装。修改历史树、增加工作树、提交与推送均按用户授权执行。

| 归属 | 实现与边界 |
|---|---|
| gem5 | [时序部件](spr/doc/README.md)、[三张模型表](spr/config/README.md)、[板级入口](../configs/spr/fs_x86_guest.py)、[SPR 装配函数](../src/python/gem5/components/spr.py)、详细核退休事实与可选 [FTC](../extras/ftc/README.md) |
| CPU 工程 | 宿主调度、运行条件、客体容量与特征、工作负载、交接位置、检查点管理、统计选择与发布 |
| FastSim-re | 通过 [FTC v2](../extras/ftc/README.md) 接收功能轨迹、公共窗口和线程计划。目标 TOML 由消费端提供 |

## 构建和共享

X86 模型使用 Intel XED v2026.08.23 安装目录的头文件与 `lib/libxed.a`，
由 `XED_ROOT` 传入。跨拍状态机使用仓内 [Boost.Ext SML](../ext/boost/README.md)，
无需动态库。MESIF、O3、MMU 和时序表随同一棵源码树维护。启用 FTC 时，在
SCons 的 defconfig 和构建两步都传 `EXTRAS=$PWD/extras/ftc`。
去掉扩展时两步都传 `EXTRAS=`，清除 SCons 保存的上次选择。
编入扩展后，平台仍需显式创建采集对象。

先在 dev 验证生产端，再由 CPU 更新 gitlink。交付时记录实际 gem5 Build ID 和运行配置。
`both` 保留原有逐核和共享统计，同时生成 `capture.ftc`。对外交付只需这个文件。
本地提交、工作区改动、二进制和远端可用性分别核对。

## FTC 生产端维护

本地对齐基点为 `e73a6c9100`，参照作者 `gem5-ftc/patches/capture.patch`
（SHA-256 `a2a0076ba0e0e5b284beb1a6f720b34b9d9bfab80f4faab361d8b60ab0832a30`）
和 `capture/plan.py`。核与 MMU 提供退休和地址事实，[FTC 扩展](../extras/ftc/README.md)
负责 FST v7、调度依赖和 FTC v2 封装。构建前无需再次应用补丁。

[SPR 入口](../configs/spr/ftc.py) 沿用 CPU 的 HANDOFF 和 Marker。
每个参与者在自己的 START 由调度探针核实身份。首个 START 同时落在公共预热的最后一条指令上，
其他核可以稍后到达。直到最后一个 END 才停止所有流，COMPLETE 只用于退出。
核对本核端点、任务归属、切换与唤醒因果链以及容器成员。任务计时资格随功能计划交付，
回放端自行选择模型、估计周期和评价结果。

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
