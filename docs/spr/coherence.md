# 私有缓存、MESIF 与供数

[私有控制器](../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm) 管理每核 L1I、L1D 和私有 L2。[共享控制器](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm) 管理 home、共享数据和目录。协议机名中的 L2 表示共享端的协议角色。权限、等待和消息发送由 SLICC 转换决定。

## 私有服务

| 资源 | 接纳和释放 |
|---|---|
| L1D | 48 KiB、12 路。三组之间按 LRU，组内四路按树形 PLRU。脏受害行占用 3 拍写回服务，重试的 Store 须重新取得机会。 |
| 私有 L2 | 2 MiB、16 路，以 PA[16:6] 选组，QLRU H00/M1/R0/U1。bit 6 划分两组，同组读获准后间隔 2 拍，独立组可并行。L2 数据响应 11 拍，需求缺失额外等待 8 拍才向下游发送。 |
| 填充 | L1 总量 16，按行奇偶每侧最多 8 个读填充，写和升级也占总量。L2 总量 48。每条实际填充释放时立即归还对应资源。 |
| 返回 | 读请求与填充返回在同一核心周期共享 3 个名额，返回本身也受 3 项上限约束。探测可用性和失败尝试不计费。 |

[L1DataService](../../src/mem/ruby/structures/L1DataService.hh) 区分已分配、数据已到、开始安装、安装结束。先到的数据可以唤醒请求者，安装仍可能等待写回。升级只取得权限名额。加入同线填充的跟随者记为 FB 命中，领头请求的真实供数层级独立记录，退休统计只对幸存指令归因。

脏 L1 供数的响应间隔为 24 拍。清洁确认只对 GETS 的无数据 ACK 增加 80 拍。带锁准备的本地 L2 数据返回附加 12 拍，等待共享升级和取得数据的重查分别延迟 22、32 拍。重查时仍需检查当前权限，旧提示不能代替正式锁读。

## MESIF 的权限、供数与通信协议

[Intel SPR XCC Uncore 指南](../../../../docs/platforms/spr/spr-xcc-uncore-performance-monitoring.pdf) §2.2（PDF 第 79 页）说明 CHA 使用 MESIF 探测本地核心，§3.1.1（第 344 页起）列出 TOR 可过滤的代码读、数据读和 RFO 等操作。下述 F 选择、确认编码和虚网映射均为校准版的模型选择。

- 私有 I 无读权限，S 可读。F 由 [home](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm) 的 `Forwarder` 指定，实际供数还要验证干净共享副本。私有 L2 淘汰干净行后，探测仍须覆盖仅存于 L1 的副本。
- E 允许独占写，M 可能持有最新脏值。存在潜在独占写者时，home 必须取得最新值或完成所有权移交。
- LLC 数据槽和 snoop filter（SF）目录项独立回收。仅释放数据槽可保留 sharer 或 owner，回收目录项前须结清召回与确认。事务暂态表项（TBE）保存尚缺的数据、应答和预留资源。

<a id="owner-backup"></a>

### 读脏行后再写

1. GETS 命中稳定脏持有者时，[私有控制器](../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm)向读取者和 home 各发一份相同的最新数据，旧持有者失效。读取者取得 E。home 保存最新副本，承担相对内存的脏责任。若读取者随后本地写，旧备份可能过期。GET_INSTR、共享探测与正在写回的快照不走这条规则。
2. [home](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm)在 `MT_IIB` 等备份和独占解锁。先到的 `EXCLUSIVE_UNBLOCK` 按地址挂起。收到 `OwnerBackup` 后更新数据、移除旧持有者，进入 `MT_MB` 并唤醒等待。此时仍须等独占解锁才能登记新 owner 并释放同线冲突。只收到其中一份不能让后来的 PUTX 或替换越过。
3. 仅在 MT、home 脏责任和有效数据槽同时存在时，允许下一个数据读或取权询问当前持有者。若仍持有干净 E/M，只回 `CLEAN_OWNER_ACK`，读时降到 S，写时退到 I。home 依据确认发送数据给原请求者，并等待对应的解锁。已写脏、只有目录或无有效备份的路径仍须从实际持有者取得最新字节。
4. 发出远端探测和最后由远端传数分开计量。读取者收到带确认的 LLC 数据，记录 LLC 来源和干净探测命中。退休统计将其归到 `XSNP_NO_FWD`，普通未检查的 LLC 来源不取得这个标志。抢占、并发淘汰和多读者合流仍需看具体转换，不能从探测发起量推算退休来源。

### 跨核干净读与 F 的交接

A、B 共享 X，A 是 F，C 发起读。

| home 的状态 | 供数与完成条件 |
|---|---|
| LLC 有最新共享数据 | home 直接供数，保留 A 为 F。`SS_GRANT` 按[接收者集合](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm)逐个核销 UNBLOCK，最后一份到达后才允许冲突请求或 SF 回收。提前回收会让短失效消息赶在长数据之前到达，可能反复触发同线重读。 |
| 仅有干净共享目录（`DS`），A 可供数 | home [只探测 A](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm)。A 向 C 发送数据并保留 S。home [核对 C 的 UNBLOCK](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm) 后才把 F 移交给 C。 |
| home 处于 `DS`，A 正在升级（`SM`），C 的读先到 home | [探测要求稳定 S 且没有 TBE](../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm)，所以 A 虽持有数据仍回 NACK。home [回退到内存](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm)，即使 B 可读也不再探测 B。 |

单目标回退可能高估内存流量。[发探测时的统计](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm)无法说明谁最终供数。若同一笔读在 LLC 无数据、A 拒绝探测后由 B 直接供数，即可排除该条件下的单目标回退假设。

回退在发内存读前预留数据 way，竞争该 way 的替换等到共享授权完成。如果内存目录的 `MEM_Inv` 占住响应队首并等待当前事务结束，后面的 NACK 或内存数据就无法解除等待。`DS_PEER` 和 `DS_PEER_MEM` 因此[按地址停放失效消息](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm)。控制器先弹出已消费的消息再唤醒等待者，避免按原到达时间重新入队的消息改变队首。

### Store RFO 怎样等到最后一个确认

普通 WB Store 可在退休前通过 `Store_Prepare` 申请权限，不发送新值。若 Store 被撤销，私有端仍结清已接纳的事务。LSQ 在退休、满足 TSO 且持有写权限后发布新值，提前取得的权限若丢失须重新申请。[写入发布与屏障](core.md)

[LSQ](../../src/cpu/o3/lsq_unit.cc) 从 SQ 队首先看 16 个位置，未解析和已经准备的写也占位置。
提交缓冲按合并后的行计费，默认 16 行。普通写的提前申请不另设按组门槛。
固定页内偏移与跨组取权的对照见[计数器实验](../../../../docs/calibration/measurement/counters/collection.yaml)。

在 [Sequencer](../../src/mem/ruby/system/Sequencer.cc) 中，较年轻的有序写
即使已取得数据也可能因尚未轮到发布而暂存。成为队首后重新进入私有控制器。
若此时 L1D 没有数据，私有 L2 仍持有可写副本，`RestoreForWrite` 会触发
一次本地回填查询。暂存次数、回填查询和提前取权缺失应分别检查。

带锁读的提前申请沿用 `Store_Prepare`，由 [RubyRequest](../../src/mem/ruby/slicc_interface/RubyRequest.hh) 上的读改写标记区分。私有 L2 独占、L1D 无副本时，为后续读申请一次本地回填。交付和被撤销都要结清同一笔准备，均不写入新值。共享行仍走原升级路径。随后真正的锁读若在 Sequencer 单独获准时发现该行正在回填且数据未就绪，就在自己的请求上留下 `FB_HIT` 观察。已经就绪的行和只有历史回填记录的行不计入。各核已接纳与完成之差应等于期末和期初待完成项之差。依赖链与显式屏障

A、B、C 共享 X，C 申请升级。home 向 A、B 发失效，向 C [发送授权](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm)，`AckCount = 0 − 3 + 1 = −2`。A、B 各自撤销本核相关副本后直接向 C 发 `+1`。C 的 TBE 从 0 开始按 [`PendingAcks -= AckCount`](../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm) 结算。

#### 确认比授权更早到达

| C 的控制器实际消费顺序 | 净额变化 | 状态与可做的事 |
|---|---|---|
| 授权 → A → B | 0 → 2 → 1 → 0 | `SM → SM_A`，B 到达触发 `AckLast`，普通写升级到 M 并发送完成消息 |
| A → 授权 → B | 0 → −1 → 1 → 0 | 首个 ACK 留在 SM，授权使其进入 `SM_A`，B 结清余数 |
| A → B → 授权 | 0 → −1 → −2 → 0 | 两次 `Ack` 均留在 SM，授权到达触发 `GrantDone`，无须再等一个 ACK |

以上顺序由[应答分类](../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm)和[共享升级转换](../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm)推导。净额依赖每个目标恰好应答一次，无法识别重复发送者。C 收齐授权与确认后发 EXCLUSIVE_UNBLOCK，home 据[发送者更新 owner](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm)。`IsPrepare` 只完成权限准备。若 C 在 `SM` 期间也被失效，[转入 IM](../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm) 后须重新取得数据，不能只等净额归零。

home 从精确共享者集合中移除写者，对剩余目标各发一次失效。授权计数和确认数取同一目标集合，重试不能增加第二份责任。

### 流式写的发布

[已提交写组](memory.md#已提交的非临时写)把 64 B 数据和有效字节掩码交给私有控制器。私有端分别识别 `StreamWrite` 和 `Flush`，共享失效、持有者快照和应答动作。流式写向 home 发送带掩码的 `STREAM_WRITE`。请求核不为这笔写发 GETX 或填充私有缓存。冷行只在 home 预留目录项和事务表项，不分配 LLC 数据槽。

| home 初态 | 收回权限 | 部分行所需的旧值 |
|---|---|---|
| NP | 没有副本 | home 向内存补读 |
| SS、DS | 向请求者以外的 sharer 发失效，等全部确认 | 有有效备份就取备份，否则与失效并行补读 |
| M | home 持有 | 用 home 数据 |
| MT、DT | 召回独占者，即使它就是请求核 | 用 `FLUSH_DATA` 中的最新值，忽略可能过期的备份 |

[home 协议](../../src/mem/ruby/protocol/MESIF_Three_Level-L2cache.sm)在权限已收回且整行写满或底值已就绪时发布。可立即完成的请求通过 `StreamReady` 直接进入 `SW_WRITEBACK`，其余先进入 `SW_WAIT`。独占者的最新值必须经过召回确认。部分行的补读与失效可以并行，先到的响应只结清自己的责任，最后一个响应触发发布。

```text
StreamReady ────────────────────┐
StreamWrite → SW_WAIT ──────────┴→ sw_publish → SW_WRITEBACK → Mem_Ack → NP
              收权和准备底值          │            保留新值并阻塞同址后继
                                    ├→ FLUSH_ACK   → 私有端 → 核内写组
                                    └→ STREAM_DATA → 内存目录
```

`sw_publish` 只在进入 `SW_WRITEBACK` 的转换中执行一次。整行取写入值，部分行按掩码覆盖底值。功能访问通过暂态区分尚未合并的字节与已经发布的完整值。内存目录在[控制器](../../src/mem/mem_ctrl.cc)接管写请求后返回确认，home 据此释放事务和目录项。实际 DRAM 写调度可以更晚发生。

接纳时按初态分别计 `ntAbsent`、`ntShared`、`ntHome`、`ntLocalRecall` 和 `ntRemoteRecall`。`ntInvTargets` 按排除写者后的实际目标计数。`ntFull`、`ntPartial` 在发布点统计，`ntReadMerge` 在发布时计部分行向内存补读，`ntOwnerMerge` 在接纳时计需要独占者提供底值的部分行。其余部分行使用 home 的有效备份。跨窗相减前需核对未发布的请求。`ntWritebackBlocked` 计流式写后继因前组尚未收到内存确认而被挂起的次数。`ntPublishCycles` 和 `ntWritebackCycles` 分别累计接纳至发布、发布至内存确认的 Ruby 周期。`ntWritebacks` 按确认记账，可能跨过窗口边界。

### 三个虚网实际承载什么

[消息长度](../../src/mem/ruby/network/Network.cc)由 `MessageSizeType` 决定。按 64 B 行、8 B 控制开销、16 B flit 计算，控制消息占 1 flit，整行数据消息占 5 flit。

| vnet | 方向与消息 | 接收端处理 |
|---|---|---|
| 0 | 私有 → home 的 GETS、GET_INSTR、GETX、UPGRADE | 区分数据读、取指、独占请求和升级，仲裁目录与暂态资源。 |
| 0 | 私有 → home 的 STREAM_WRITE | 携带字节掩码，数据按整行占用网络。 |
| 1 | home → 内存目录的 STREAM_DATA、home → 私有端的 FLUSH_ACK | 发布时分别发送完整数据与控制应答。 |
| 0 | 私有 → home 的 PUTX | 带数据时按 `Writeback_Data` 发送，旧 victim 等写回确认。 |
| 0 | home 取数或 [DMA](../../src/mem/ruby/protocol/MESI_Two_Level-dma.sm) 读写 → [内存目录](../../src/mem/ruby/protocol/MESI_Two_Level-dir.sm) | 需要时召回脏 owner。DMA 写发送完整数据消息，目录按 `Len` 合并有效字节。 |
| 1 | 内存目录 → home 的 INV | 作为 `MEM_Inv` 处理，等待必要的召回、回写或确认。 |
| 1 | 数据、ACK、NACK → 请求方或 home | 按暂态接收数据、结算确认或安排回退。 |
| 2 | home → 私有的 INV、转发 GETS/GETX、定向 F 探测 | 检查权限及阵列预算，返回确认、数据或 NACK。 |
| 2 | 私有 → home 的 UNBLOCK、EXCLUSIVE_UNBLOCK | 结束共享授权、转发或独占交接。 |
