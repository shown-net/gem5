# SPR 跨拍状态与可见时间

沿用[普通 Load 和依赖乘法](README.md)的例子。Load 在 LQ 中等数据时，IMUL 可能已经拿到端口，甚至正在等下一拍的读点。两条指令各有动态身份，内存请求还有自己的身份。判断下一步要看谁持有工作、哪个条件已经满足、接收者本拍是否还会观察。

**定稿**保留跨拍生命周期的 SML 表。每次 `process_event` 同步完成一次裁决，由持有者立即执行具名动作。队列、物理值、年龄、带宽、端口和期限都由 C++ 部件维护。下表用箭头表示状态转移，`X` 表示本次生命周期结束。最早可见时点还受[同拍顺序](system.md#同一个-tick-中能看到什么)和剩余资源约束。错过观察点就等下一个合法边沿。

[核心边沿](../../src/cpu/o3/sml/core_edge.hh)、单轮扫描和[分片发送](../../src/base/sml/memory_progress.hh)直接使用 C++。操作数读点由部件提供本次就绪事实，恢复按截断序号判断是否放行。可重复的提示允许被拒，必需转移按 [Machine::advance](../../src/base/sml/machine.hh) 的方式在 `gem5.fast` 也检查结果。

## 从取字到分配

```text
取指目标 → 字节请求 → 来源等待 → IDQ 逐项接纳 → Rename 确认
组齐且信用充足时分配
  ├─ ROB 预留 → 驻留 → 退休或清理
  └─ IQ 预留  → 驻留 → 执行、重放或撤销
```

| 持有者和状态 | 事件、守卫及转移 | 部件动作与最早可见时间 | 取消 |
|---|---|---|---|
| 每线程 FTQ 的 [FetchPath](../../src/cpu/o3/sml/fetch_path.hh) | `Lock` 使 Open → HeadOnly，`Revoke` 进入 Revoked，BAC 修复后 `Restart` 回 Open | 只允许开放路径供给。锁定时仅队首可继续，重启后在下一个可用的 Fetch 观察点取目标 | 撤销连队首也停止，旧目标的回复不修复新路径 |
| [Fetch 的每个字节请求](../../src/cpu/o3/fetch.hh) | 有效目标 → 翻译 → 就绪或重试 → 在途 → 返回。同线程任一活跃请求仍在翻译时暂停新前瞻。前瞻转需求沿用同一请求 | 按请求、路径代次和权限核对 64 B 块，回包次拍可用，每拍最多供给 32 B | 撤销未交付字节，迟到回包只结清原请求 |
| [来源服务与 IDQ](../../src/cpu/o3/frontend.cc) 的每组交付 | 最老来源就绪且有宽度和空位，等待 → 部分接纳 → 交付完毕。下游逐项确认 | 每次 `enqueueUnit` 才计一个来源单位。`acceptedItem` 归还物理信用，`accepted` 确认成员。拍初空位允许直送，同拍回收的槽可补入，正成本项最早下拍再发 | 截断未送和未确认的年轻成员，已发生的来源接纳不回扣 |
| [DynInst](../../src/cpu/o3/dyn_inst.hh) 上独立的 ROB 和 IQ [StageClaim](../../src/cpu/o3/sml/stage_claim.hh) | 完整组获准后 `Reserve` 使 Vacant → Reserved，接收端 `Arrive` 后转 Resident | 分配时冻结需求。按定稿默认值，a 拍分配，ROB、IEW 最早 a+1、a+2 处理到达。驻留不重复收费 | 在途用 `Withdraw`，驻留用 `Release`。ROB 组的预留和驻留都清零才归还组信用，IQ 按自己的消费或重放释放 |
| 每个可在 Rename 计算的 [RenameValue](../../src/cpu/o3/sml/rename_value.hh) | Ordinary 经 `Compute` 进入 AtRename，或经 `Wait` 进入 Deferred。最后一个真源的 `Wake` 使 Deferred → Queued | 接纳前可 `Reconsider`。接纳后直接计算或排队一次，`Publish` 才让物理版本可见 | `Cancel` 终止未发布工作，映射和已发布版本按恢复边界回收 |

## Load 的地址、翻译与回复

地址动作取得服务后，原 [LSQRequest](../../src/cpu/o3/lsq.hh) 持有整笔访问。等待翻译、等待较老写和等待下游重试都可能停留在同一次发射内。只有原地址服务失效且确实重新发射，才重新竞争 AGU。

```text
Fresh → Translating → Ready
Ready
  ├─ 本地完成 → Returned
  └─ Offering
       ├─ 全部接纳 → InFlight → 最后回复 → Returned
       └─ 未全部接纳 → Retry → 恢复资格 → Offering
Translating、Ready 或 Retry → Stop → Faulted
任一状态 → Detach → X     原请求仍负责结清已接纳的片段和回调
```

| 持有者和状态 | 事件、守卫及转移 | 部件动作与最早可见时间 | 取消 |
|---|---|---|---|
| 每请求的 [MemoryProgress](../../src/base/sml/memory_progress.hh) | `Translate` 开始翻译，最后一片返回后按地址顺序确定有效前缀。`Translated` 进入 Ready，可直接取得物理地址时从 Fresh 进入 Ready | LSQ 在翻译服务点核对原请求。有效前缀才可发包，`Stop` 进入 Faulted，故障交原指令 | 首片接纳前若翻译过期，撤回候选并重取地址。已接纳片段保留原身份 |
| [每个 TLB 查询](../../src/arch/x86/tlb.cc) | 一级未命中 → 等 STLB 结果 → 命中、使用期间到达的填充或交 Walker | 到期时核对请求、两级失效代次和地址空间。复查权限后才可交付有效叶项 | 已撤销则结束，上下文变化使幸存者重新查询 |
| [取指映射的容量替换](../../src/arch/x86/tlb.cc) | 先撤销被替换页的字节与物理校验记录，再由新翻译供给 | DSB 的失效代次拒收旧填充，已译码的连续片段数决定何时重新安装。相同内容已装入时保留最早可用拍 | 在途访问仍按地址空间代次和权限检查，已交付指令继续执行 |
| 每笔翻译的 [WalkProgress](../../src/base/sml/walk_progress.hh) 和领头请求的 [WalkerState](../../src/arch/x86/pagetable_walker.cc) | 同上下文、代次及 4 KiB 子页且类型允许才合并。`Merge` 使 Queued → Following，跟随者只保留请求、回调、访问方式、入队时刻和响应状态。`Separate` 后才建立遍历对象并按年龄重新排队。领头者获槽后 `Start` 进入 Serving。[相邻页翻译](translation.md) 使用独立的领头请求，不能合并 | 逐级前缀或 PTE 服务。下游拒绝等端口重开，回复到期才推进。`Reply` 结束 Walker 服务。后续读仍有在途 STLB 查询时由响应队列接管回调，否则直接判权。最终数据访问重新竞争 L1D | 领头请求撤销但仍有活跃跟随者时服务继续。全部撤销则停发并收回在途包，`Cancel` 结束服务。失效后幸存者重新查询 |
| 每个 Walker [ServiceSlot](../../src/base/sml/service_slot.hh) | `Acquire` 使 Idle → Busy，退出服务时 `Release` 转 Recovering，复用期限到达后 `Mature` 回 Idle | 数据侧 4 槽。只有 Busy 进入遍历占用积分。释放后最快隔 8 拍重新授予，可在下一次申请时检查到期 | 排队取消不占槽。已占槽服务待在途责任结清后释放一次 |
| 每次未决等待的 [ServiceWait](../../src/base/sml/service_wait.hh) | Waiting 收到 `StillBlocked` 继续等，`Resumed` 直接续走，`MustIssue` 转 Contending | 旧写就绪时复查字节。跨行组装等需要竞争的资源只有 `Granted` 后才能用，失去资格时 `Invalidated` 回 Waiting | `Cancel` 可结束任一未完成阶段，已耗资源按实际所有者归还 |
| [LSQ 发送与返回](../../src/cpu/o3/lsq.cc) | Ready 或 Retry 经 `Offer` 进入 Offering。`Admission` 按是否全部接纳转 InFlight 或 Retry。最后的 `Received` 或本地 `LocalComplete` 进入 Returned | 本地带宽不足等下一轮，下游拒收等 `recvReqRetry`。收齐有效数据并完成必要组装后竞争共享读完成宽度，写回后才能唤醒 IMUL | `Detach` 断开消费者。回复完成数据和随包失效处理后核销，不写入已复用的槽 |
| [每条 L1 填充](../../src/mem/ruby/structures/L1DataService.hh) | 私有读的 Transfer 使 Waiting → Returning 并归还总信用。Returning 接收 Data 时归还读 bank 名额。Waiting 或 Returning 由 Data 转 Ready，Grant 转 Installing，LastBeat 完成 | C++ 按字节数预留总线拍。SLICC 触发传回、供数与重试，重复到数不再增加就绪计数 | 撤销释放尚持有的信用和条目，保留已预留的传输拍。升级只有信用 |

例如两个片段按地址顺序发送。第一片接纳，第二片被拒，已接纳数为 1，回复数为 0。第一片先回来，两数都变成 1，整笔仍在 Retry。通知重开后只尝试第二片。若此时已撤销，就停止尝试。若第二片已接纳才撤销，仍要等它返回。片段身份和已接纳前缀由 C++ 持有，不能用当前在途数推断下一个发送位置。详见[跨行访问](memory.md#翻译与跨行)。

## 依赖乘法的读点与执行

每个动态执行操作持有一份 [OperandProgress](../../src/cpu/o3/sml/operand_progress.hh)。[IQ](../../src/cpu/o3/inst_queue.cc) 持有候选和源依赖，执行部件持有已经授予的服务与结果期限。

```text
Waiting → 提示 → Predicted
  ├─ 提示过期 → Waiting
  └─ 提前授予 → Reading
Waiting 或 WaitReal → 真实输入就绪 → Candidate
  ├─ 普通授予并锁存 → Executing
  ├─ 授予后仍须复查 → Reading
  └─ 路径未通 → WaitReal
Reading
  ├─ 读成功 → Executing
  └─ 读失败 → WaitReal
Executing → Finish → Completed
```

| 事件和守卫 | 转移与实际动作 | 最早可见时间 |
|---|---|---|
| `Hint`，仍驻留且具备提前读资格 | Waiting → Predicted，与普通候选竞争。未获准的提示经 `HintExpired` 回 Waiting | 设读在 n 拍获缓存接纳，合格 IMUL 可在 n+4 或 n+5 竞争。提示自身不占端口 |
| `InputsReady`，所需真实输入到齐 | Waiting 或 WaitReal → Candidate，路径仍不可用时 `PathDelayed` 回 WaitReal | 选择前的写回可参与当拍竞争，选择后最早下拍 |
| `PortGranted`，本轮实际取得所需端口 | 普通路径直接锁存并进入 Executing。预测或显式读点进入 Reading，保留未确认的依赖 | 授予当拍扣端口。显式即时读点在选择后复查，整数提前读在下一拍复查 |
| `ReadDue`，复核源版本与所选端口的可达性 | 成功进入 Executing。失败转 WaitReal，清除此尝试的执行和写回责任，保留 IQ、已锁存输入和已耗间隔 | 失败后只等真实输入再竞争。若 n+4 获准、n+5 读失败，n+12 重新获准并启动，则端口计两次，执行只归 n+12 |
| `ResultDue`，独立效果的输入与期限均满足 | WaitReal、Candidate 或 Executing 中可发布该效果，不替其余输入完成。执行结束时 `Finish` 使 Executing → Completed | 按各输出的[结果期限](core.md#读点转发与唤醒)发布。已交付的值、PRF 写回和退休各有自己的观察点 |
| `Cancel`，原动态操作落在截断范围内 | 从未完成状态进入 X，撤下未生效的候选、读点和结果，清理年轻依赖者 | 在所属部件看到截断时生效。已耗端口和已发生的执行启动均保留 |

按[定稿统计](../../../../docs/simulation/spr-statistics.md)，端口、执行启动和退休分别计数。旧二进制的端口授予不能直接还原读点失败后实际启动的次数。

## 较老写与发布

若同一 Load 前面有 Store，先在 [LSQ](memory.md) 查实际有效的物理字节。能前递时，读沿本地结果服务推进。写仍须独立完成发布。

| 持有者和状态 | 事件、守卫及转移 | 部件动作与最早可见时间 | 取消 |
|---|---|---|---|
| [SQ 项](../../src/cpu/o3/lsq_unit.hh)和 [MemDepUnit 项](../../src/cpu/o3/mem_dep_unit.hh) 各自的 [Join](../../src/base/sml/join.hh) | Empty → 第一项到达 → 另一项到达 → X。分别汇合地址与数据、寄存器与排序 | 第二个不同条件满足时产生一次资格，重复通知无新候选。实际发送仍需许可 | 撤销原项时丢弃等待，迟到通知不能移给新项 |
| 每笔有效写的 [StoreProgress](../../src/cpu/o3/sml/store_progress.hh) | Speculative 经 `Permit` 转 Eligible。普通写等待退休许可，特殊写按非推测执行许可。直接写 `Start` → Sending，`Accept` → Published | 提前取权只准备权限。写服务点检查顺序和端口，拒收仍等重试。`Finish` 才结清直接写，只有已接纳的直接写归还对应 TSO 预留 | 推测项可撤销，已接纳的权限准备仍收尾。交给已提交缓冲时 SQ 项可先结束，写组接手发布 |
| 每个已提交 [StoreGroup](../../src/base/sml/store_group.hh) | Fresh 经 `Ordinary` 转 Ready。NT 经 `OpenLine` 转 Combining，`SealLine` 后转 Ready。`Reject` 进入或保持 Retry，`Sent` 转 InFlight | 接纳时记录组和逻辑写。NT 整行此时归还合并槽，部分行保留到 `Received`。发布应答时归还在途信用并进入 X | 已提交组不随年轻路径撤销。重试保留同一组、掩码和真实字节来源，不重复接纳 |

## 重定向、暂停与有序读

恢复序号标识一次截断，动态指令序号限定撤销范围。两者分开判断。以下是定稿的线程恢复过程。

```text
截断到达 → 等对应 IEW 确认 → 释放旧引用一次 → 映射可见 → 等整组分配 → 正常
         └ 确认误判或机器清除时，同时开始恢复映射 ┘
等待确认、恢复映射或等待分配 → 新截断覆盖 → 等最新 IEW 确认
```

| 持有者和状态 | 事件、守卫及转移 | 部件动作与最早可见时间 | 取消或覆盖 |
|---|---|---|---|
| 每线程 [CommitRedirect](../../src/cpu/o3/sml/commit_redirect.hh) | `Arm` 使 Idle → Delay，拍初 `Expire` 转 TrapReady。写上下文由 Idle 转 ContextReady，重复写合并 | 异常期限到达或上下文写已就绪，Commit 仲裁后 `Apply` 回 Idle。已过观察点的接收者最早下一拍见截断 | `Clear` 清除待处理请求和对应期限。ROB 为空仍须处理有效的延迟异常 |
| 每线程 [Rename 恢复](../../src/cpu/o3/sml/recovery.hh) | `Start` 记录截断序号和映射可见拍，进入 Waiting。合格 `Observed` 使 Waiting → Restoring，`Visible` 使 Restoring → Allocating | 离开 Waiting 时释放旧引用一次。若映射已可见可在同一拍进入 Allocating。正确路径和整组信用齐备、实际分配后 `Grant` 结束等待 | 新截断接管未归还引用并改写可见拍。旧确认不解锁新截断。清空线程时重置 |
| 每线程 [PauseService](../../src/cpu/o3/sml/pause_service.hh) | 首次 `Admit` 使 Idle → Pending，匹配退休反馈 `Retire` 后转 Serving。到期 `Release` 转 Chained，连续 PAUSE 可直接进入 Serving | Rename 在服务期限结束后重新开放，跳拍只扣实际等待时间。不会排空写缓冲 | 截断覆盖持有者时清除等待，插入其他指令则结束连续状态 |
| IQ 中每笔 [TimestampService](../../src/cpu/o3/sml/timestamp_service.hh) | RDTSCP 在 ROB 头取得服务资格，Clock 和 Ports 并行。时限到达 `Elapsed`、最后一次整数端口 `Grant` 分别结束各区 | 两区均结束后，Commit 下一次检查才能放行原指令。内部动作不另造退休指令 | 截断或清空时移除对应动态序号的未完成服务，已发生的端口消耗保留 |

例如 Rename 第 20 拍观察到第 8 次截断，映射需 5 拍恢复。第 21 拍收到第 7 次确认，仍保留旧引用。第 22 拍收到第 8 次确认，立即归还这批引用。若正确路径数据和信用已经齐备，第 25 拍可以分配。若确认迟至第 27 拍才到，映射早已可见，第 27 拍即可尝试分配。两段等待取较晚的终点。
