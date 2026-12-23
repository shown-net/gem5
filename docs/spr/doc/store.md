# Store 单元

一条写指令退休时，另一个核未必已经能读到新值。核心可以在退休前请求权限，退休后由写缓冲按序发布并接收应答。写的等待可以与后续计算重叠，也会在缓冲满或遇到栅栏时重新显现。

## 地址、数据与写权限

以 `mov [rdi], rax` 为例。地址依赖 RDI，数据依赖 RAX。模型为写地址和写数据分配不同的端口。分成独立动作的形式允许一方先完成，两者靠同一个写队列（SQ）项汇合。联合请求则要同时拿到所需端口。

合格的普通写在知道地址后可以提前请求写权限。它不携带新值。若指令被撤销，已接纳的权限请求仍要处理，错误路径的值不会发布。若其他核在真正发布前使该权限失效，写还要重新申请。

以一串乘法产生待写数据为例。地址如果独立，默认情况下申请权限可以和乘法同时进行。改成用乘积寻址，就要等到最后一条乘法返回。[四个时点](../config/parameters.md#访存写发布与顺序服务)只控制独立请求何时具备资格。[SQEntry::bindStore](../../../src/cpu/o3/lsq_unit.cc) 在派发确定事务深度之后，记下普通写、带屏障的写或特殊操作，另记非临时属性。`SQEntry::recordWrite` 等地址到达再区分普通、拆分、受限和有序访问。每次真正尝试前还要核对异常、翻译是否仍有效、顺序以及更老的同一行读。

普通写的权限请求绕过 Sequencer 的按行请求队列。若更老的读还在等这行，尚未获得退休许可的年轻写不能抢先成为缺失的首请求。[issueStorePrepareRequests](../../../src/cpu/o3/lsq_unit.cc) 在阻塞读上置 `blocksStorePrepare`。翻译结束、写回、重发或失效时，`retryPrepareAfterRead` 消费该标记并通知 SQ。下一次写服务按当时队列重新检查，期间被撤销或重新翻译的写不会沿用旧判断。读者无需保留写指令的指针，执行统计也不参与唤醒。选择等待数据时，由写数据抵达通知。退休时申请的请求必须赶在 SQ 移交写组之前。

[L1 SLICC](../../../src/mem/ruby/protocol/MESIF_Three_Level-L1cache.sm) 按权限状态接手。`PrepareCold` 和 `PrepareUpgrade` 发起事务。`PreparePresent` 中的 E/M 及可供数的独占填充记入 `sequencer.storePrepare.present`，IM/SM 及其后续在途阶段记入 `inProgress`。后两组各自归还本次请求的在途名额。正在取得权限与已可发布数据之间仍可能隔着应答、私有传输和更早的写组。所有提示都没有回到核心的写完成响应。

带锁读改写也可以有提前准备阶段。真正读值和建立锁定关系仍要等提交许可，重新检查翻译与权限。提前准备不能代替显式栅栏或原子操作的顺序要求。

每个 [SQ 槽](../../../src/cpu/o3/lsq_unit.hh) 只在收到数据时记录实际字节，下一次使用该槽时可以复用空间。地址与数据先到的顺序都合法，后到者要核对宽度。进入直接发送或写组时另存提交的字节，包不引用已归还的 SQ 槽。

## 普通写怎样离开核心

在普通可回写（WB）内存上，模型按 x86 的 TSO（Total Store Order）规则安排发布。同一核的写可以有多笔在途，其他核仍应按程序顺序观察到这些写。退休许可到达后，符合条件的写从 SQ 按序移入已提交写缓冲。普通写只允许并入尚未发出的同一行尾组。缓冲按行占用，每个有效字节保留最新值和来源。

假设只剩一个行位置。两笔相邻写修改 A 行的不同字节，第三笔写 B 行。前两笔可以共用最后一个位置，第三笔留在 SQ。若第一笔早已发出，即使第二笔仍写 A 行，也不能再改动已经交给缓存的包。年轻读还可能从这些暂存字节[前递](load.md)。

[StoreSources](../../../src/cpu/o3/physical_byte_coverage.hh) 记的是原始写的行内偏移、宽度与序号。只有一笔写或后一次写完整覆盖前一次时，一条记录就能表示来源。首次有多个写者的字节同时存活时，才按字节展开。后续合并继续改动自己的字节。即使一笔 8 字节写只剩低 4 字节，它的来源宽度仍是 8。

普通写和非临时写共用 `StoreGroup` 的下发状态。图中的应答是发布应答。

```mermaid
stateDiagram-v2
    state "新组 Fresh" as Fresh
    state "合并中 Combining" as Combining
    state "待发送 Ready" as Ready
    state "等重试 Retry" as Retry
    state "已接纳 InFlight" as InFlight
    Fresh --> Ready : 普通写
    Fresh --> Combining : 非临时写开组
    Combining --> Ready : 封行
    Ready --> Retry : 拒收
    Retry --> Retry : 再次拒收
    Ready --> InFlight : 接纳
    Retry --> InFlight : 重试成功
    InFlight --> [*] : 收到发布应答
```

## 已提交的非临时写

非临时写（NT）给出数据复用意图。这里描述的是普通 WB 内存上的合格用户态单行写，例如 MOVNTDQ。模型没有把整页改成写合并（WC）内存类型。MOVNTDQA 在普通 WB 上仍走读路径。相关指令和排序要求见 [Intel SDM 卷二](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html)。

NT 写跳过普通写的提前取权，按物理行合并。连续写满一行时，可以直接用新数据覆盖整行。若只写了一部分，共享端还要找回未写字节。写满、槽位压力、冲突、等待期限、写类型切换或栅栏都可能使开放组停止合并。

- 不同行可以并行推进。同一行的后继要等前一组的发布应答。
- 整行写被 Ruby 接纳后即可归还合并槽，部分行写要保留到应答。两者都占用独立的在途名额。
- 拒收时保留原组和字节掩码。重新发送不会重新收集数据。

## 栅栏等到什么时候

MFENCE 要等此前相关写组的发布应答。SFENCE 到达 ROB 头时，若此前只剩能按序交给普通 WB 缓冲的写和已进入该缓冲的写，后续写的可见次序仍由 Ruby 的 TSO 路径保证，SFENCE 可以先完成。直接发送的请求、特殊访问、事务和 NT 写组保留排空要求。

对整行 NT 写，模型还从最后一组被接纳时起设置一段最短间隔。它和等待应答的时间重叠，较晚的条件满足后才开始 SFENCE 或 MFENCE 自身服务。仅部分行的序列不设置这段额外期限。

合并槽分组、封行策略和整行栅栏间隔都属于模型近似。核内归还在途名额后，共享端仍可能在等内存应答，见[流式写的发布](coherence.md#流式写的发布)。

**实现入口**　[写队列与缓冲](../../../src/cpu/o3/lsq_unit.cc) · [StoreGroup](../../../src/base/sml/store_group.hh) · [有序写请求](../../../src/mem/tso_ordered_store.hh) · [带锁准备](../../../src/mem/locked_prepare.hh) · [Sequencer](../../../src/mem/ruby/system/Sequencer.cc) · [写服务配置](../config/parameters.md#访存写发布与顺序服务)

[整机总览](README.md) · [退休与恢复](commit.md) · [LLC 与缓存一致性](coherence.md)
