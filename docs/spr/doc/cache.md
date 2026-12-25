# 私有缓存

两条 Load 请求同一行。第一条已经触发 L2 取数，第二条到达时，数据可能还在传回途中。第二条可以加入已有请求，却还不能取得值。**一行正在填充、数据已经可读、数据已经装入 L1，是不同的状态。**

## 每核有哪些资源

[《优化手册》§2.4](README.md#设计依据与边界)给出服务器版 Golden Cove 的 2 MiB 中级缓存、16 个填充缓冲项和 48 个中级缓存缺失队列项。dev 默认给每个核心配备 2 MiB 私有 L2，用后两项分别限制 L1 和 L2 的并发缺失。名额何时归还由模型的状态转换决定。

每个核心另有独立的 L1 指令缓存和 L1 数据缓存。Ruby 的 `MESIF_Three_Level-L1cache.sm` 统一管理三者，文件名中的 L1 代表私有控制器。名为 `L2cache.sm` 的协议机负责[共享 LLC 与目录](coherence.md)。

- 取指从 L1I 取字节。若同核 L1D 持有更新的代码副本，取数还得考虑这个副本。[取指前端](frontend.md)负责确认字节何时可用于译码。
- 普通读写从 L1D 访问数据。读请求、填充返回、写回和安装各有资源约束。即使标签命中，仍可能等待阵列或返回带宽。
- 私有 L2 接收一级缺失。命中时先预约读服务。若只有同核 L1I 保存有效数据，私有控制器直接取出这份数据，跳过 LLC。没有本地副本时才占用下一级填充名额，经互连向共享端发请求。

## 改一条私有权限要看哪几处

[私有协议](../../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm) 的 `getCacheEntry` 取得行责任，`getDEntry`、`getIEntry` 和 `getL2Entry` 分别找三个阵列中的字节。CPU 端口在处理本次请求时区分稳定权限、缺失的 L1D 副本和仍可旁读的升级。一次读命中在动作内用同一条目更新替换状态并给 Sequencer 供数。重试要重新查，不能跨转移借用旧条目。

[SLICC 的生成器](../../../src/mem/slicc/symbols/StateMachine.py)在一次成功转移后先调用 `setState`，再调用 `setAccessPermission`。前者始终更新目录和在途事务。后者比较目录**上次发布的访问权限**。仅协议状态改变、访问权限未变时，可以省去再次查找和写入三个阵列。失效仍要清锁，目录不存在时也照常处理。

这个做法依赖私有协议的分配位置。新开数据路只出现在无副本或可读状态转为忙的路径。以后如果允许在权限不变时加一份新副本，必须为新副本单独发布权限。调试构建会检查已有副本是否一致。[CacheMemory::setL1Permission](../../../src/mem/ruby/structures/CacheMemory.cc)保留读权限变化时对预查结果的撤销。写入新字节也有自己的撤销动作。

## 私有 L2 选组与填充

默认私有 L2 用物理地址 `PA[16:6]` 选组，完整的物理行地址区分标签。两个地址页内偏移相同，也可能因物理页号不同而进入不同组。读服务另用 `PA[6]` 选择 bank。同组冲突影响谁能驻留，同 bank 争用影响谁能先读，两个问题要分开看。

同一 bank 的读要满足启动间隔，不同 bank 可以并行预约，共享一条回传路径。模型再按 `PA[7]` 把同一 bank 分成两半。预约时，只用另一半尚未开始传回的读来抵扣启动间隔。已进入 Returning 的读不再与新的阵列访问重叠，仍占读名额，计算共享传回路径的周转时也仍计入。每行仍须实际占用传输带宽，空闲期间也不能积攒额度。这是对连续访问吞吐的近似，不能据此推断芯片内部的物理分组。

L1 已确认需要从私有 L2 补行时，先检查两条通道能否继续发出，再选 L1 牺牲行，最后检查 L2 的预约窗口。两边可一起起步。一边的下一次可用时刻若比另一边和当前拍中较晚者还超前一拍以上，就先让它等待。空闲的一边即使始终没有请求，时钟推进也会重新开放发出。这个规则限制单边连续预约，不改变相依命中时延或填充项总量。

### 一行数据返回时释放了什么

下图是 `FillInstallTable` 的 SML 状态。私有 L2 读命中单独经过 Returning，其他供数路径可以直接报告数据已到。

```mermaid
stateDiagram-v2
    state "等数据 Waiting" as Waiting
    state "传回中 Returning" as Returning
    state "数据已到 Ready" as Ready
    state "安装中 Installing" as Installing
    [*] --> Waiting
    Waiting --> Returning : 私有读开始传回
    Returning --> Ready : 数据到达
    Waiting --> Ready : 其他来源供数
    Ready --> Installing : 取得安装带宽
    Installing --> [*] : 最后一次传输完成
```

以没有额外排队的普通私有 L2 数据读为例。默认响应共 11 个核心周期，**其中最后 4 拍已经用于传回**。开始传回时归还 L1 填充的总名额，读 bank 的名额要到数据抵达才归还。因此别的 bank 可能先接到新读，而原 bank 仍然满载。

数据到达后可以交给等待该行的读请求。若脏行写回正在占用安装路径，填充还要等到安装资源可用。只升级权限的操作没有整行数据要装入。把所有资源都保留到最后，或者数据一到就全释放，都会改变后续请求能否进入。

[L1 协议](../../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm)用 `FB_S`、`FB_E`、`FB_M` 表示数据和权限齐备、安装尚未结束。在此期间新到的操作数读默认走 `Load → joinRead → readReadyFill`。关闭 `forward_ready_fill` 后，`WaitInstall` 将这笔读留在同址等待队列，`installFill` 唤醒后重新检查标签与权限。此时没有登记跟随包，也不会先占一个回包名额。已登记的首读和早到的跟随读、页表读、预取及写权限路径都保留各自的规则。

### 一条回填通道怎样服务多行

[填充表](../../../src/mem/ruby/structures/L1DataService.hh)只给每个填充保存阶段。通道上保留一份正在传的行号、开始拍和末拍，另有一个允许下次授予的拍。假设每拍送 8 字节，64 字节的行在第 10 拍获准，第 17 拍可完成，第 18 拍才可再发。脏行写回可以把下一次授予推迟，已经开始的传输仍在第 17 拍结束。控制器晚看了一拍，旧行仍然可以完成。

- 默认按拍重试。一次 `Fill_Retry` 消耗一次控制器转移，[TimerTable::defer](../../../src/mem/ruby/structures/TimerTable.cc) 把该行的可试时刻移到下一拍，其他行可继续竞争。
- 开启 `ordered_fill_install` 时按就绪时间选一行，同拍已在队列中的行取低地址。若端口忙，`holdHead` 将它保留到端口可能空闲再查。获得带宽后只等末拍。中途收到 `Inv`，`discardReadyFill` 撤销该行的定时和填充，下一行即可检查，但不能抢回已经预约的拍。安装前读、协议消息与写回仍能推进。

两种策略在有积压时可能给出不同的安装顺序、接纳量和返回时刻。若还需限制已返还信用的填充占据多少记录，可配 `l1_fill_tracking_entries`。它与普通填充、权限升级共用。默认不另设此限，协议事务表仍有上限。


同一行的读可以一起取得字节，仍各自占用返回带宽。失效后重试沿用原读包的接纳时刻，只保留最后一次尝试的查找和供数记录。

### 同一行的四个读谁先拿到数据

[SequencerRequest](../../../src/mem/ruby/system/SequencerRequest.hh) 里要分开看三件事。接纳把包放进行队列。SLICC 查到首读或跟随读时，用 `registerReadFill` 在这个节点记下 `Leader` 或 `Follower`。数据可用时，[selectFillReads](../../../src/mem/ruby/structures/L1DataService.hh) 在同一个队列里选出已登记的包。首个查到缺失的读可能比队首年轻。尚未登记的共享读要留在原位，独占操作不能越过它。

[readFillCallback](../../../src/mem/ruby/system/Sequencer.cc) 先选完整批，按接纳顺序供数。供数一旦选定就把该节点标成 `Supplied`。同步回调里新到的请求不参加这批选择，也不受已供数的节点阻挡。锁定读的配对写会移到原来等待者前面，判断行内顺序也沿用这个位置。积压响应保留独立的旧字节和原包。功能写仍可更新在队快照。

如果另一核先要走权限，[私有 SLICC](../../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm) 要分开看撤销发生在哪一步。

- 在 `L2_S`，`Inv` 经 `cancelLocalL2` 撤去计时和未完成的填充。[retryInvalidatedFill](../../../src/mem/ruby/system/Sequencer.cc) 只撤去读的登记和旧查找资格，原包用原身份重试。再次登记不新增一次 CPU 接纳。
- 在 `FB_S`，已经选中的读有了自己的字节。此时撤销的是安装资格，不能让已经送到队列的包再交付一次。

### 同拍先给谁用

默认积压包在 CPU 之前争取所有可用名额。[`queued_fill_before_cpu`](../config/parameters.md#cache) 可以让 CPU 先选，或把积压回包分在 CPU 两侧。假设每拍三项共享额度，队列非空，先准许一个回包。CPU 接纳两个新请求后，回包就要等下一拍。若 CPU 只送出一个请求，还有一个名额可以当拍继续回包。

[serviceQueuedFills](../../../src/mem/ruby/system/Sequencer.cc) 两次读取同一个核心拍和同一份用量。仅当还有积压且共享与回包额度都没耗尽，才预约本拍的第二次调用。没有积压的即时供数仍在原协议动作里争用名额。供数、传包与 LSQ 完成是三个独立时点。[PacketQueue](../../../src/mem/packet_queue.cc) 还会把发送事件排到未来的 Tick，改变先后并不保证同一核心拍写回。

### 怎样区分供数和排队

[`readService` 统计](../config/observation.md)按包完成时的路径归类。从接纳到私有端选中数据的时间包含排队和重试，再到 Sequencer 交付的差值反映返回等待。每个跟随包从自己的接纳时刻计时。一个跨行读可以贡献两个完成包，退休时对同一事件只计一次。被清除的投机访问也可能完成，不能用完成包数替代退休指令数。

## 同行独立读的复查

[LSQ](load.md#同行读写和双写合并)已经确认一笔读与较老普通写的字节不重叠，为什么私有端还要再查？送包之后，其他核仍可能申请写权限，读者原本看到的行可能已经失效。

Sequencer 在申请、重试和实际取数前核对行内顺序、写掩码和请求身份。只有 L1D 保持稳定可读、没有行锁、冲突暂态或待处理探测时，才允许这笔读越过较老写。条件改变时撤掉本次阵列查询，把读留在原行队列里等待。这条捷径不允许越过旧写去新建缺失填充。

**实现入口**　[私有协议](../../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm) · [填充与读服务](../../../src/mem/ruby/structures/L1DataService.hh) · [缓存阵列](../../../src/mem/ruby/structures/CacheMemory.cc) · [Sequencer](../../../src/mem/ruby/system/Sequencer.cc) · [缓存配置](../config/parameters.md#cache)

[整机总览](README.md) · [LLC 与缓存一致性](coherence.md)

## 等待安装与端口开放

填充已经能向读者供数时，若安装持续落后，核心可能完成整段循环而许多行仍在等 L1 端口。限制后续读的准入能让模型体现这些尚未释放的资源。

用一条 64 字节行、每拍传 8 字节的例子追代码。

1. [SML 的 FillInstallTable](../../../src/mem/ruby/structures/L1DataService.hh) 在 `Ready + Grant` 后进入 `Installing`。若授予拍是 10，末拍是 17，下次授予最早在 18。传输起止时刻和下一次开放时刻只存一份。写回可以将 18 推迟，不能把 17 一起推迟。
2. [L1 协议的 fill_in](../../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm) 能在末拍执行 `Fill_Install`，或在失效时执行 `discardReadyFill`。发出 `Flush` 的核必须等这一行能被清除，其他核的 `Inv` 则可以在传输中途取走权限。把两者都放进一个不可中断的等待会丢掉协议行为。
3. [TimerTable](../../../src/mem/ruby/structures/TimerTable.cc) 决定下一次让控制器检查哪一行。默认每拍把失败的行移到后面。开启 `cache.ordered_fill_install` 时保留队首，等端口可能开放或传输到末拍。撤销时下一个等待者可马上尝试，原预约的带宽仍然有效。

这项改动同时改变了控制器能处理其他请求的机会。重试越少，同一拍能接收的新行越多。应同时看读者完成数、已安装行数和未释放的记录。模型允许在 L2 开始传回时归还缺失信用。要单独限制仍需跟踪的记录，包括等待安装的读、普通写和权限升级，改 `cache.l1_fill_tracking_entries`。默认 0，只保留已有的各类资源限制。
